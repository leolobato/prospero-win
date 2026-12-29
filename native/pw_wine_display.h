/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_WINE_DISPLAY_H
#define PW_WINE_DISPLAY_H
/*
 * The title's side of Wine's PS5 user driver (wine/ps5/pw_wine_sink.h).
 *
 * win32u hands each frame to the present sink on one of Wine's threads. The
 * sink only copies it into a PwWineFrameBox, a frame larger than the box
 * reduced to the screen; the title's own thread takes the
 * newest frame and shows it, so the display backend never runs on a Wine
 * thread and a slow flip never stalls Wine. The same thread reads the pad and
 * turns it into Wine input with the game profile's bindings: buttons send
 * keys or mouse buttons, and a stick can move the pointer. In xinput mode it
 * also becomes the game's XInput controller (the sink's gamepad slot),
 * without the buttons bound to keys or mouse buttons.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "../src/pw_present.h"
#include "../src/pw_game_profile.h"
#include "../src/pw_input_map.h"
#include "../src/pw_script_input.h"
#include "../wine/ps5/pw_wine_sink.h"
#include "pw_pad_ps5.h"

typedef struct PwWineFrameBox {
    pthread_mutex_t lock;
    uint8_t *pixels;              /* the caller's storage; rows packed, width * 4 bytes */
    size_t capacity;
    uint32_t screen_width, screen_height;
    int scaling;                  /* PW_PRESENT_SCALE_*, how the box is shown */
    uint32_t width, height;       /* the newest frame as kept */
    uint32_t source_width, source_height;         /* and as Wine sent it */
    uint32_t rejected_width, rejected_height;     /* the first frame rejected */
    uint64_t sequence;            /* frames put */
    uint64_t rejected;            /* invalid */
} PwWineFrameBox;

/* The box's counters and sizes, for the log. */
typedef struct PwWineFrameStats {
    uint64_t sequence, rejected;
    uint32_t width, height, source_width, source_height, rejected_width, rejected_height;
} PwWineFrameStats;

/* A box keeping frames of at most bytes (width * height * 4) in storage,
 * which the caller owns: a title's libc heap is too small for frames, so it
 * lends its own memory. bytes holds at least a frame of the screen the box
 * is shown on, screen_width by screen_height, with scaling
 * (PW_PRESENT_SCALE_*). 0, or -1. */
int pw_wine_frame_box_init(PwWineFrameBox *box, uint8_t *storage, size_t bytes,
                           uint32_t screen_width, uint32_t screen_height, int scaling);
void pw_wine_frame_box_destroy(PwWineFrameBox *box);
/* Keep a copy of a BGRA frame, top-down, stride in bytes. A frame larger
 * than the box (a 2560x1440 or 3840x2160 desktop) is kept reduced to the
 * screen, with the pixels the box's scaling would show of it; whole-pixel
 * scaling can't shrink, so it reduces to fit. 0, or -1 when it is invalid. */
int pw_wine_frame_box_put(PwWineFrameBox *box, const void *bgra, uint32_t width,
                          uint32_t height, uint32_t stride);
/* When a frame newer than *seen was put, copy it into out (at most
 * capacity bytes), describe it in view, update *seen and return 1; 0 when
 * there is nothing new, -1 when out is too small. */
int pw_wine_frame_box_take(PwWineFrameBox *box, uint64_t *seen, uint8_t *out,
                           size_t capacity, PwPresentView *view);
/* The box's counters and sizes, all of one moment; zeros without a box. */
void pw_wine_frame_box_stats(PwWineFrameBox *box, PwWineFrameStats *stats);

/* Wine input for one pad batch's edges under a profile's bindings: a
 * release for each bound button in released, then a press for each in
 * pressed, as a key or a mouse button. Returns how many were written (at
 * most max). */
size_t pw_wine_game_inputs(const PwGameInput *input, uint32_t pressed, uint32_t released,
                           PwWineInput *out, size_t max);

/* Keys that answer a dialog box (a game's message box) from the pad, for a
 * controller preset, which sends a dialog nothing: Cross is Enter (the
 * focused or default button), Circle Escape (cancel, or close), the D-pad's
 * right and down Tab and its left and up Shift+Tab (the next or previous
 * button). A press and its release for each button in pressed, in that
 * order. Returns how many were written: at most max, never half a key. */
size_t pw_wine_dialog_keys(uint32_t pressed, PwWineInput *out, size_t max);
/* The DualSense buttons pw_wine_dialog_keys answers: Cross, Circle, the D-pad */
#define PW_WINE_DIALOG_BUTTONS (0x4000u | 0x2000u | 0x10u | 0x20u | 0x40u | 0x80u)

/* Digital key emulation for one analog stick. Direction bits are retained
 * across frames so key-down is sent only on a threshold crossing, and every
 * held direction is released when the controller disconnects.
 *
 * For titles that read the keyboard for movement and cannot be configured
 * to use a stick axis: one stick drives the four direction keys. */
typedef struct PwWineKeyboardStick { uint8_t held; } PwWineKeyboardStick;
size_t pw_wine_keyboard_stick_step(const PwGameInput *input, uint8_t stick_x, uint8_t stick_y,
                                  int connected, PwWineKeyboardStick *state,
                                  PwWineInput *out, size_t max);

/* The DualSense buttons a profile binds to a key or a mouse button (none
 * and unset are not bound). */
uint32_t pw_wine_bound_buttons(const PwGameInput *input);

/* The pad as the game's controller has it under a profile's bindings: a
 * copy of pad in out without the bound buttons, held or in an edge, and
 * with a bound L2 or R2's analog trigger at rest. A bound button sends
 * only its key or mouse button (pw_wine_game_inputs), not the controller's
 * button as well. A bound touchpad is its click only: the finger on it
 * stays. */
void pw_wine_pad_unbound(const PwPadPs5 *pad, const PwGameInput *input, PwPadPs5 *out);

/* The DualSense as an XInput gamepad: its held buttons (Cross A, Circle B,
 * Square X, Triangle Y, L1/R1 shoulders, L3/R3 thumbs, Options Start,
 * Create Back, a touchpad click Back on its left half and Guide on its
 * right, by where it began: touch_left), the analog triggers, and the sticks
 * scaled to -32768..32767 with y up. 1 and the state in out while the pad
 * is connected, 1 and a neutral state while the system has it
 * (intercepted); 0 and a neutral state otherwise. The sink numbers the
 * packets. */
int pw_wine_game_pad(const PwPadPs5 *pad, PwWinePad *out);

/* A motor's XInput speed (0..65535) as the DualSense's level (0..255), at
 * percent of the game's vibration ([input] rumble). */
uint8_t pw_wine_rumble_level(uint32_t speed, uint32_t percent);

/* The DualSense as a PlayStation controller (a DualShock 4 on the game's
 * HID bus): the gamepad as pw_wine_game_pad has it, except that a touchpad
 * click is no XInput button, and its extras in extra: the click, Create as
 * Share, and the finger on the touchpad (where it is, or where a held
 * click began). Both are neutral while the system has the pad or it is
 * disconnected. Returns as pw_wine_game_pad does. */
int pw_wine_game_pad_playstation(const PwPadPs5 *pad, PwWinePad *out, PwWinePadExtra *extra);

/* Controller 0 before the title's controller first comes: connected and
 * idle. SDL looks for XInput controllers once, when it starts, and a title
 * has no device arrival to tell it of one that comes later (a controller
 * that is bridged in after the title starts). arrived is the caller's, 0 at
 * the start; it is set once pad is connected, and from then on connected
 * (what pw_wine_game_pad returned) is passed through as it is, so a pad that
 * goes is gone. Returns whether controller 0 is connected; out (and extra,
 * when given) are neutral while it waits. */
int pw_wine_pad_until_first(const PwPadPs5 *pad, int connected, int *arrived, PwWinePad *out,
                            PwWinePadExtra *extra);

/* A script build's scripted controller (src/pw_script_input.h) added to
 * the real one in pad, which pw_wine_game_pad filled (connected says
 * whether it is): the scripted buttons join the held ones, and each stick
 * the script holds off centre takes the real stick's place. With scripted
 * set (the macro drives a controller), controller 0 stays connected
 * without a DualSense. Returns whether it is connected; a neutral pad
 * when not. */
int pw_wine_script_pad(PwWinePad *pad, int connected, const PwScriptPad *script, int scripted);

/* A stick's pointer motion not yet sent, in 1/65536 pixels. Wine keeps
 * the pointer's position: the title sends only motion, as a mouse does
 * (patch 0670), so a game can move or clip the pointer itself and motion
 * against an edge still reaches it. */
typedef struct PwWinePointer {
    int64_t x, y;
} PwWinePointer;

enum { PW_WINE_POINTER_DEADZONE = 20 };   /* of 128, stick noise at rest */

/* Move by a stick position (0..255 each axis, 0x80 centred) held for
 * elapsed_us, at up to speed pixels per second at full tilt, on a squared
 * curve past the dead zone. 1 and a MOUSE_MOVE of the whole pixels moved
 * in out when there are any (the fraction is kept for the next step),
 * else 0. */
int pw_wine_pointer_step(PwWinePointer *pointer, uint8_t stick_x, uint8_t stick_y,
                         uint32_t speed, uint32_t elapsed_us, PwWineInput *out);
/* The input map (src/pw_input_map.h) on the pad as the game should see it
 * (seen: the menu, the keyboard and the touchpad hold have had it): mapped
 * is seen with the controller the map sends in place of its buttons, sticks
 * and triggers, ready for pw_wine_game_pad or, with dualshock set,
 * pw_wine_game_pad_playstation (the finger on the touchpad stays); out gets
 * the keys, mouse buttons, motion and wheel, room for
 * PW_INPUT_MAP_EVENT_MAX. Returns how many. dualshock says the game's
 * controller is a DualShock 4 whatever the map's mode (a [launcher] preset
 * in playstation mode makes it one): it has no Guide, so a map in another
 * mode sends Guide nowhere rather than as the touchpad's click. */
size_t pw_wine_input_map(PwInputMapState *state, const PwGameInput *input, const PwPadPs5 *seen,
                         uint32_t tick_us, int dualshock, PwPadPs5 *mapped, PwWineInput *out, size_t max);
/* What the map holds, let go (pw_input_map_release); pad, the real one, is
 * what stays away from the game until let go, NULL for nothing. */
size_t pw_wine_input_map_release(PwInputMapState *state, const PwGameInput *input, const PwPadPs5 *pad,
                                 PwWineInput *out, size_t max);

/* Releases Wine's input queue refused, to post again before anything else:
 * a key or mouse button let go that never reaches Wine stays down there. */
enum { PW_WINE_BACKLOG = 64 };
typedef struct PwWineBacklog {
    PwWineInput events[PW_WINE_BACKLOG];
    size_t count;
} PwWineBacklog;
/* Post the backlog, then events, in order, through post (pw_wine_post_input).
 * From the first refusal on nothing more is posted this call, so nothing
 * overtakes a release still waiting: releases (a key or mouse button let
 * go) join the backlog, once each, and the rest is dropped. Returns how many
 * were posted; refused, when not NULL, gets how many of events were not
 * (dropped, or kept back for later). */
size_t pw_wine_post_inputs(PwWineBacklog *backlog, const PwWineInput *events, size_t count,
                           int (*post)(const PwWineInput *), size_t *refused);
#endif
