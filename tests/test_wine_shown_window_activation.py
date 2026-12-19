#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the PS5 user driver's activation of a shown window (patch 1070's
ps5_WindowPosChanged, activate_newest_window and ps5_WindowMessage) against a
model of the window manager and the message queues.

No window manager activates windows here. A Direct3D 9 game hid its window
before a display mode change, which left no foreground window, and the
device showed it again with SWP_NOACTIVATE: the window stayed inactive and
the game stopped drawing. The driver gave the foreground to the newest shown
window only from ProcessEvents, which keyboard and mouse input reach and a
controller never does. A top-level window shown while no window has the
foreground now posts itself a driver message, and the window's thread
activates the newest shown window when it reads it, not inside the
SetWindowPos that showed it. Nothing is posted while a window has the
foreground, for a window hidden or moved while shown, for a child window, or
in a process without the title's input. The handler looks again: a foreground
window that came meanwhile stays, and with no window shown nothing is
activated. The window shown last is picked (one hidden and shown again
included), and never one minimized, disabled or WS_EX_NOACTIVATE. A control
build of the series without 1070 posts nothing.

ps5drv.c is a file of the series (patch 0400 creates it), so it is rebuilt
from the patches alone, without a Wine checkout."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

from test_wine_pad_notice import function, patched_ps5drv

FIX = "1070-win32u-ps5-activate-a-window-shown-while-none-has-the-foreground.patch"


def driver_code(source):
    """The window list, the activation message and the functions under test, from ps5drv.c."""
    # the declaration that lets the window functions use last_shown_window before its definition
    source = source.replace("static HWND last_shown_window(void);\n", "")
    start = source.index("struct ps5_window\n{")
    window = source[start:source.index("};", start) + 2]
    define = next(line for line in source.splitlines() if line.startswith("#define WM_PS5_ACTIVATE_NEWEST "))
    parts = [define, window, function(source, "static struct ps5_window *find_window( HWND hwnd )")]
    for signature in ("static HWND last_shown_window(void)",
                      "static HWND activate_newest_window(void)",
                      "static LRESULT ps5_WindowMessage( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )",
                      "static void ps5_WindowPosChanged( HWND hwnd, HWND insert_after, HWND owner_hint, "
                      "UINT swp_flags,"):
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
typedef intptr_t LRESULT;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM;
typedef struct { long left, top, right, bottom; } RECT;
typedef struct window_tag *HWND;
struct window_surface;
struct window_rects { RECT window, client, visible; };
#define TRUE 1
#define FALSE 0
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define WS_MINIMIZE 0x20000000
#define WS_DISABLED 0x08000000
#define WS_EX_NOACTIVATE 0x08000000
#define GA_PARENT 1
#define GCW_ATOM (-32)
#define WS_VISIBLE 0x10000000
#define SWP_NOZORDER 0x0004
#define SWP_NOACTIVATE 0x0010
#define SWP_SHOWWINDOW 0x0040
#define SWP_HIDEWINDOW 0x0080
#define WM_WINE_FIRST_DRIVER_MSG 0x80001000
#define DIALOG_CLASS_ATOM 32770
#define TRACE(...) do { } while (0)
#define WARN(...) do { } while (0)
#define FIXME(...) do { } while (0)
enum { PS5_MAX_WINDOWS = 64 };

static BOOL intersect_rect(RECT *dst, const RECT *a, const RECT *b)
{
    dst->left = a->left > b->left ? a->left : b->left;
    dst->top = a->top > b->top ? a->top : b->top;
    dst->right = a->right < b->right ? a->right : b->right;
    dst->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    return dst->left < dst->right && dst->top < dst->bottom;
}
static BOOL union_rect(RECT *dst, const RECT *a, const RECT *b)
{
    RECT r = { a->left < b->left ? a->left : b->left, a->top < b->top ? a->top : b->top,
               a->right > b->right ? a->right : b->right, a->bottom > b->bottom ? a->bottom : b->bottom };
    *dst = r;
    return TRUE;
}
static BOOL EqualRect(const RECT *a, const RECT *b) { return !memcmp(a, b, sizeof(*a)); }

static pthread_mutex_t screen_lock = PTHREAD_MUTEX_INITIALIZER;
static int lock_held;
static void lock_screen(pthread_mutex_t *m) { pthread_mutex_lock(m); lock_held = 1; }
static void unlock_screen(pthread_mutex_t *m) { lock_held = 0; pthread_mutex_unlock(m); }
#define pthread_mutex_lock lock_screen
#define pthread_mutex_unlock unlock_screen

/* The model: handles are small numbers; the desktop is 100. */
#define H(n) ((HWND)(uintptr_t)(n))
#define DESKTOP H(100)
static unsigned styles[16];
static unsigned ex_styles[16];
static HWND parents[16];
static HWND foreground_model;
static int set_foreground_calls;
static int in_set_window_pos;      /* inside the SetWindowPos that runs WindowPosChanged */
static struct { HWND hwnd; UINT msg; } posted[16];
static int posted_count;
static int input_model = 1;        /* the title's input is there (not a helper process) */
static int fake_next_input(void *input) { (void)input; return 0; }
static int (*next_input)(void *input);
static UINT layout_generation;
static UINT show_count;

static HWND NtUserGetForegroundWindow(void) { return foreground_model; }
static BOOL NtUserSetForegroundWindow(HWND hwnd)
{
    /* activation sends WM_ACTIVATE and friends to the window: never from
     * inside the SetWindowPos that showed it */
    assert(!in_set_window_pos && !lock_held);
    set_foreground_calls++;
    foreground_model = hwnd;
    return TRUE;
}
static BOOL NtUserPostMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    assert(!lock_held && !wparam && !lparam);
    posted[posted_count].hwnd = hwnd;
    posted[posted_count++].msg = msg;
    return TRUE;
}
static long NtUserGetWindowLongW(HWND hwnd, int index)
{
    assert(index == GWL_STYLE || index == GWL_EXSTYLE);
    return index == GWL_STYLE ? styles[(uintptr_t)hwnd] : ex_styles[(uintptr_t)hwnd];
}
static HWND NtUserGetAncestor(HWND hwnd, UINT how) { assert(how == GA_PARENT); return parents[(uintptr_t)hwnd] ? parents[(uintptr_t)hwnd] : DESKTOP; }
static HWND get_desktop_window(void) { return DESKTOP; }
static unsigned get_class_long(HWND hwnd, int index, BOOL ansi) { (void)hwnd; (void)index; (void)ansi; return 0; }
static void clear_screen_rect(const RECT *rect) { (void)rect; assert(lock_held); }
static void present_screen_for_change(void) { assert(lock_held); }
static UINT windows_under(HWND hwnd, const RECT *rect, HWND *found) { (void)hwnd; (void)rect; (void)found; return 0; }
static void repaint_window(HWND hwnd) { (void)hwnd; assert(!lock_held); }
static void tell_dialog(HWND foreground) { (void)foreground; assert(!lock_held); }

/*WINDOWS*/

static struct ps5_window windows[PS5_MAX_WINDOWS];
static UINT window_count;

/*CODE*/

static const struct window_rects full = { {0, 0, 1920, 800}, {0, 0, 1920, 800}, {0, 0, 1920, 800} };

static void reset(void)
{
    window_count = 0;
    memset(styles, 0, sizeof(styles));
    memset(ex_styles, 0, sizeof(ex_styles));
    memset(parents, 0, sizeof(parents));
    foreground_model = 0;
    set_foreground_calls = posted_count = 0;
    next_input = input_model ? fake_next_input : NULL;
}

/* SetWindowPos with the window's style already changed, as win32u does */
static void set_window_pos(UINT n, BOOL visible, UINT flags, const struct window_rects *rects)
{
    if (visible) styles[n] |= WS_VISIBLE;
    else styles[n] &= ~WS_VISIBLE;
    in_set_window_pos = 1;
    ps5_WindowPosChanged(H(n), 0, 0, flags, rects, NULL);
    in_set_window_pos = 0;
}

/* the window's thread reads its messages */
static void pump(void)
{
    for (int i = 0; i < posted_count; i++) {
        assert(posted[i].msg == WM_PS5_ACTIVATE_NEWEST);
        assert(ps5_WindowMessage(posted[i].hwnd, posted[i].msg, 0, 0) == 0);
    }
    posted_count = 0;
}

int main(void)
{
    /* The display mode change: the game's window, the foreground one, is
     * hidden, which leaves no foreground window, then the device shows it
     * again without activating it. It posts itself the message, and reading
     * it activates the window. */
    reset();
    set_window_pos(1, TRUE, SWP_SHOWWINDOW, &full);
    foreground_model = H(1);
    pump();
    assert(!set_foreground_calls);
    set_window_pos(1, FALSE, SWP_HIDEWINDOW, &full);
    foreground_model = 0;
    assert(!posted_count);
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOZORDER, &full);
    assert(posted_count == 1 && posted[0].hwnd == H(1));
    assert(!set_foreground_calls);
    pump();
    assert(set_foreground_calls == 1 && foreground_model == H(1));

    /* A window shown while another has the foreground: nothing posted. */
    reset();
    foreground_model = H(5);
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    assert(!posted_count);

    /* Moved or resized while shown, with no foreground window: nothing
     * posted (only a window that appears). */
    reset();
    set_window_pos(1, TRUE, SWP_SHOWWINDOW, &full);
    pump();
    foreground_model = 0;
    set_foreground_calls = 0;
    {
        struct window_rects moved = { {10, 10, 650, 490}, {10, 10, 650, 490}, {10, 10, 650, 490} };
        set_window_pos(1, TRUE, SWP_NOZORDER, &moved);
    }
    assert(!posted_count);

    /* A child window: nothing posted. */
    reset();
    parents[2] = H(1);
    set_window_pos(2, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    assert(!posted_count);

    /* A process without the title's input (a helper): nothing posted. */
    reset();
    next_input = NULL;
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    assert(!posted_count);

    /* A foreground window came before the message was read: it stays. */
    reset();
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    assert(posted_count == 1);
    foreground_model = H(7);
    pump();
    assert(!set_foreground_calls && foreground_model == H(7));

    /* The window was hidden again before the message was read, and none is
     * shown: nothing is activated. */
    reset();
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    set_window_pos(1, FALSE, SWP_HIDEWINDOW, &full);
    pump();
    assert(!set_foreground_calls && !foreground_model);

    /* Two windows shown: the newest shown one gets the foreground. */
    reset();
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    set_window_pos(2, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    pump();
    assert(set_foreground_calls == 1 && foreground_model == H(2));

    /* The game's window, first in the list, is hidden and shown again after
     * an overlay was shown: it was shown last, so it gets the foreground. */
    reset();
    set_window_pos(1, TRUE, SWP_SHOWWINDOW, &full);
    set_window_pos(2, TRUE, SWP_SHOWWINDOW, &full);
    set_window_pos(1, FALSE, SWP_HIDEWINDOW, &full);
    set_window_pos(2, FALSE, SWP_HIDEWINDOW, &full);
    pump();
    set_foreground_calls = 0;
    foreground_model = 0;
    set_window_pos(2, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
    assert(posted_count == 2);
    pump();
    assert(set_foreground_calls == 1 && foreground_model == H(1));

    /* A window that can't be activated, shown with no foreground window:
     * nothing posted, and it is never picked. */
    {
        static const struct { unsigned style, ex_style; } inactive[] = {
            { WS_MINIMIZE, 0 }, { WS_DISABLED, 0 }, { 0, WS_EX_NOACTIVATE },
        };
        for (UINT k = 0; k < sizeof(inactive) / sizeof(inactive[0]); k++) {
            reset();
            styles[3] = inactive[k].style;
            ex_styles[3] = inactive[k].ex_style;
            set_window_pos(3, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
            assert(!posted_count);
            assert(!activate_newest_window() && !set_foreground_calls);
            /* the game window shown before it is the one activated */
            reset();
            styles[3] = inactive[k].style;
            ex_styles[3] = inactive[k].ex_style;
            set_window_pos(1, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
            set_window_pos(3, TRUE, SWP_SHOWWINDOW | SWP_NOACTIVATE, &full);
            assert(posted_count == 1);
            pump();
            assert(set_foreground_calls == 1 && foreground_model == H(1));
        }
    }
    return 0;
}
'''


def build_and_run(folder, name, code):
    start = code.index("struct ps5_window\n{")
    end = code.index("};", start) + 2
    harness = HARNESS.replace("/*WINDOWS*/", code[:end]).replace("/*CODE*/", code[end:])
    (folder / f"{name}.c").write_text(harness)
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-pthread", "-Wno-unused-function", "-Wno-unused-parameter"]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    subprocess.run([str(folder / name)], check=True)


def main():
    source = patched_ps5drv()
    control = patched_ps5drv(skip={FIX})
    assert "WM_PS5_ACTIVATE_NEWEST" not in control, "the control build already activates a shown window"
    assert "NtUserPostMessage" not in function(control, "static void ps5_WindowPosChanged( HWND hwnd, "
                                                        "HWND insert_after, HWND owner_hint, UINT swp_flags,")
    # win32u hands the driver's posted messages to pWindowMessage
    assert ".pWindowMessage = ps5_WindowMessage," in source, "the driver does not take its activation message"
    with tempfile.TemporaryDirectory() as directory:
        build_and_run(Path(directory), "activation", driver_code(source))
    print("wine shown window activation passed: a top-level window shown while no window has the foreground posts "
          "itself a message, and reading it activates the newest shown window, outside SetWindowPos; nothing posted "
          "while a window has the foreground, for a moved window, a child, or without the title's input; a "
          "foreground window that came meanwhile stays, and with none shown nothing is activated; the window shown "
          "last wins, never a minimized, disabled or no-activate one; the control without 1070 posts nothing")


if __name__ == "__main__":
    main()
