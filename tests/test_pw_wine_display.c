/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "../native/pw_wine_display.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_frames(void)
{
    PwWineFrameBox box;
    PwPresentView view;
    uint8_t source[3 * 16], out[64], small[8], storage[48];
    uint64_t seen = 0;

    for (size_t i = 0; i < sizeof(source); i++) source[i] = (uint8_t)i;
    assert(pw_wine_frame_box_init(NULL, storage, 48, 4, 3, PW_PRESENT_SCALE_FIT) == -1);
    assert(pw_wine_frame_box_init(&box, NULL, 48, 4, 3, PW_PRESENT_SCALE_FIT) == -1);
    /* The storage holds a frame of the screen, or the box is refused. */
    assert(pw_wine_frame_box_init(&box, storage, 0, 4, 3, PW_PRESENT_SCALE_FIT) == -1);
    assert(pw_wine_frame_box_init(&box, storage, 47, 4, 3, PW_PRESENT_SCALE_FIT) == -1);
    assert(pw_wine_frame_box_init(&box, storage, 48, 0, 3, PW_PRESENT_SCALE_FIT) == -1);
    assert(pw_wine_frame_box_init(&box, storage, 48, 4, 0, PW_PRESENT_SCALE_FIT) == -1);
    assert(pw_wine_frame_box_init(&box, storage, 48, 0xffffffffu, 0xffffffffu, PW_PRESENT_SCALE_FIT) == -1);
    assert(!pw_wine_frame_box_init(&box, storage, sizeof(storage), 4, 3, PW_PRESENT_SCALE_FIT));
    assert(pw_wine_frame_box_take(&box, &seen, out, sizeof(out), &view) == 0);

    /* Rows are packed: a 3x2 frame with a 16-byte stride keeps 12 bytes a row. */
    assert(!pw_wine_frame_box_put(&box, source, 3, 2, 16));
    assert(pw_wine_frame_box_take(&box, &seen, small, sizeof(small), &view) == -1 && seen == 0);
    assert(pw_wine_frame_box_take(&box, &seen, out, sizeof(out), &view) == 1 && seen == 1);
    assert(view.pixels == out && view.width == 3 && view.height == 2 && view.stride == 12 &&
           view.bytes == 24);
    assert(!memcmp(out, source, 12) && !memcmp(out + 12, source + 16, 12));
    assert(pw_wine_frame_box_take(&box, &seen, out, sizeof(out), &view) == 0);

    /* Only the newest of several frames is taken. */
    assert(!pw_wine_frame_box_put(&box, source, 1, 1, 4));
    assert(!pw_wine_frame_box_put(&box, source + 4, 2, 1, 8));
    assert(pw_wine_frame_box_take(&box, &seen, out, sizeof(out), &view) == 1 && seen == 3);
    assert(view.width == 2 && view.height == 1 && !memcmp(out, source + 4, 8));

    /* Refusals: invalid, stride below a row. The first one's size is kept. */
    assert(pw_wine_frame_box_put(&box, NULL, 1, 1, 4) == -1);
    assert(pw_wine_frame_box_put(&box, source, 0, 1, 4) == -1);
    assert(pw_wine_frame_box_put(&box, source, 1, 0, 4) == -1);
    assert(pw_wine_frame_box_put(&box, source, 2, 1, 4) == -1);
    assert(pw_wine_frame_box_put(&box, source, 0x40000000u, 2, 0xffffffffu) == -1);
    assert(box.rejected == 5 && box.sequence == 3);
    assert(box.rejected_width == 1 && box.rejected_height == 1);
    assert(pw_wine_frame_box_put(NULL, source, 1, 1, 4) == -1);
    assert(pw_wine_frame_box_take(&box, NULL, out, sizeof(out), &view) == -1);
    assert(pw_wine_frame_box_take(&box, &seen, NULL, sizeof(out), &view) == -1);
    assert(pw_wine_frame_box_take(&box, &seen, out, sizeof(out), NULL) == -1);
    pw_wine_frame_box_destroy(&box);
    pw_wine_frame_box_destroy(&box);              /* a second destroy is harmless */
    pw_wine_frame_box_destroy(NULL);
    assert(pw_wine_frame_box_put(&box, source, 1, 1, 4) == -1);
    assert(pw_wine_frame_box_take(&box, &seen, out, sizeof(out), &view) == -1);
}

/* A frame larger than the box is kept reduced to the screen, and shows the
 * pixels the whole frame would have. */
static void test_large_frames(int mode)
{
    enum { SCREEN_W = 1920, SCREEN_H = 1080, BOX = 1920 * 1200 * 4 };
    static const struct { uint32_t width, height, kept_width, kept_height; } sizes[] = {
        { 1920, 1200, 1920, 1200 },               /* the most the box keeps as it is */
        { 1920, 1201, 1726, 1080 },
        { 2560, 1440, 1920, 1080 }, { 3840, 2160, 1920, 1080 },
        { 2880, 2160, 1440, 1080 },               /* a 4:3 window on a 3840x2160 desktop */
        { 3840, 1600, 1920, 800 }, { 2160, 3840, 607, 1080 },
    };
    uint8_t *storage = malloc(BOX), *out = malloc(BOX);
    uint32_t *source = malloc((3840u + 16u) * 3840u * 4u);
    uint8_t *direct = malloc(SCREEN_W * SCREEN_H * 4), *kept = malloc(SCREEN_W * SCREEN_H * 4);
    PwWineFrameBox box;
    PwPresentView view;
    uint64_t seen = 0;
    /* Whole-pixel scaling can't shrink: such a frame is shown fitted. */
    const int as = mode == PW_PRESENT_SCALE_INTEGER ? PW_PRESENT_SCALE_FIT : mode;

    assert(storage && out && source && direct && kept);
    assert(!pw_wine_frame_box_init(&box, storage, BOX, SCREEN_W, SCREEN_H, mode));
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const uint32_t width = sizes[i].width, height = sizes[i].height, pitch = width + 16u;

        for (uint32_t y = 0; y < height; y++)
            for (uint32_t x = 0; x < pitch; x++)
                source[(size_t)y * pitch + x] = x < width ? y << 12 | x : 0xffffffffu;
        assert(!pw_wine_frame_box_put(&box, source, width, height, pitch * 4u));
        assert(box.source_width == width && box.source_height == height);
        assert(pw_wine_frame_box_take(&box, &seen, out, BOX, &view) == 1 && seen == i + 1);
        if (i && mode == PW_PRESENT_SCALE_STRETCH)
            assert(view.width == SCREEN_W && view.height == SCREEN_H);
        else assert(view.width == sizes[i].kept_width && view.height == sizes[i].kept_height);
        assert(view.stride == view.width * 4u && view.bytes == view.stride * view.height);

        const PwPresentFrame whole = { (const uint8_t *)source, width, height, pitch * 4u,
                                       PW_PRESENT_BGRX8 };
        const PwPresentFrame reduced = { view.pixels, view.width, view.height, view.stride,
                                         PW_PRESENT_BGRX8 };
        const PwPresentTarget to_direct = { direct, SCREEN_W, SCREEN_H, SCREEN_W * 4,
                                            SCREEN_W * SCREEN_H * 4 };
        const PwPresentTarget to_kept = { kept, SCREEN_W, SCREEN_H, SCREEN_W * 4,
                                          SCREEN_W * SCREEN_H * 4 };
        assert(pw_present_scale(&whole, as, 0, &to_direct, NULL) == PW_OK);
        /* 1920x1200, kept whole, is still too tall for whole-pixel scaling. */
        assert(pw_present_scale(&reduced, i ? mode : as, 0, &to_kept, NULL) == PW_OK);
        assert(!memcmp(direct, kept, SCREEN_W * SCREEN_H * 4));
    }
    PwWineFrameStats stats;
    pw_wine_frame_box_stats(&box, &stats);
    assert(stats.sequence == sizeof(sizes) / sizeof(sizes[0]) && !stats.rejected);
    assert(stats.source_width == 2160 && stats.source_height == 3840 && !stats.rejected_width);
    assert(stats.width == view.width && stats.height == view.height);
    pw_wine_frame_box_destroy(&box);
    pw_wine_frame_box_stats(&box, &stats);
    assert(!stats.sequence && !stats.width);
    free(storage);
    free(out);
    free(source);
    free(direct);
    free(kept);
}

/* Wine's threads put while the title's thread takes. */
static PwWineFrameBox shared;
static uint8_t shared_storage[16];

static void *producer(void *arg)
{
    uint32_t pixels[4];

    (void)arg;
    for (uint32_t i = 1; i <= 2000; i++) {
        for (int p = 0; p < 4; p++) pixels[p] = i;
        assert(!pw_wine_frame_box_put(&shared, pixels, 2, 2, 8));
    }
    return NULL;
}

static void test_threads(void)
{
    pthread_t thread;
    PwPresentView view;
    uint32_t out[4], last = 0;
    uint64_t seen = 0;

    assert(!pw_wine_frame_box_init(&shared, shared_storage, sizeof(shared_storage), 2, 2, PW_PRESENT_SCALE_FIT));
    assert(!pthread_create(&thread, NULL, producer, NULL));
    while (last < 2000) {
        if (pw_wine_frame_box_take(&shared, &seen, (uint8_t *)out, sizeof(out), &view) != 1)
            continue;
        /* never a torn frame, never older than the last one taken */
        assert(out[0] == out[1] && out[1] == out[2] && out[2] == out[3] && out[0] >= last);
        last = out[0];
    }
    assert(!pthread_join(thread, NULL) && seen == 2000);
    pw_wine_frame_box_destroy(&shared);
}

static const char preset_text[] =
    "[input]\nl1 = z\nr1 = slash\ncross = space\nr2 = mouse_left\nl2 = mouse_right\n"
    "square = none\n";
enum { L1 = 0x400u, R1 = 0x800u, CROSS = 0x4000u, SQUARE = 0x8000u, L2 = 0x100u, R2 = 0x200u,
       CIRCLE = 0x2000u };

static void test_inputs(void)
{
    PwGameInput input;
    PwWineInput events[8];

    pw_game_input_init(&input);
    assert(pw_game_input_parse((const uint8_t *)preset_text, sizeof(preset_text) - 1, &input) == PW_OK);
    assert(pw_wine_game_inputs(&input, L1 | CROSS | CIRCLE | SQUARE, 0, events, 8) == 2);
    assert(events[0].type == PW_WINE_INPUT_KEY && events[0].code == 0x20 && events[0].down == 1);
    assert(events[1].code == 'Z' && events[1].down == 1 && !events[1].x && !events[1].y);

    /* Releases come first; mouse bindings send buttons; unbound and none send nothing. */
    assert(pw_wine_game_inputs(&input, R2 | L2, L1 | CROSS, events, 8) == 4);
    assert(events[0].code == 0x20 && !events[0].down && events[1].code == 'Z' && !events[1].down);
    assert(events[2].type == PW_WINE_INPUT_MOUSE_BUTTON && events[2].code == 1 && events[2].down);
    assert(events[3].type == PW_WINE_INPUT_MOUSE_BUTTON && events[3].code == 0 && events[3].down);
    assert(pw_wine_game_inputs(&input, R1 | L1, 0, events, 1) == 1 && events[0].code == 'Z');
    assert(pw_wine_game_inputs(&input, 0, 0, events, 8) == 0);
    assert(pw_wine_game_inputs(NULL, L1, 0, events, 8) == 0 && pw_wine_game_inputs(&input, L1, 0, NULL, 8) == 0);
}

static void test_pointer(void)
{
    PwWinePointer pointer = { 0, 0 };
    PwWineInput move;

    /* At rest and inside the dead zone nothing moves. */
    assert(!pw_wine_pointer_step(&pointer, 0x80, 0x80, 1200, 16000, &move));
    assert(!pw_wine_pointer_step(&pointer, 0x80 + PW_WINE_POINTER_DEADZONE, 0x80 - PW_WINE_POINTER_DEADZONE,
                                 1200, 1000000, &move));
    assert(!pointer.x && !pointer.y);
    /* Full tilt for a second is the speed's worth of motion, right or up. */
    assert(pw_wine_pointer_step(&pointer, 0xff, 0x80, 300, 1000000, &move) == 1);
    assert(move.type == PW_WINE_INPUT_MOUSE_MOVE && move.x == 300 && move.y == 0 && !move.code && !move.down);
    assert(pw_wine_pointer_step(&pointer, 0x80, 0x00, 1200, 1000000, &move) == 1);
    assert(move.x == 0 && move.y == -1200);
    /* Motion has no edge: held, it keeps coming, which is what scrolls a
     * strategy game's map with the pointer against the screen's edge. */
    for (int i = 0; i < 3; i++) {
        assert(pw_wine_pointer_step(&pointer, 0xff, 0xff, 20000, 1000000, &move) == 1);
        assert(move.x == 20000 && move.y == 20000);
    }
    /* Half tilt is slower than half speed (squared curve). */
    assert(pw_wine_pointer_step(&pointer, 0x80 + 74, 0x80, 1000, 1000000, &move) == 1);
    assert(move.x > 200 && move.x < 300 && move.y == 0);
}

static void test_pointer_fraction(void)
{
    PwWinePointer pointer = { 0, 0 };
    PwWineInput move;
    int32_t right = 0, left = 0;
    int moves = 0;

    /* Steps smaller than a pixel add up: 60 px/s for 100 frames of 16 ms is
     * 62914/65536 of a pixel a step: 95 whole pixels, sent a pixel at a time,
     * with the fraction kept. */
    for (int i = 0; i < 100; i++)
        if (pw_wine_pointer_step(&pointer, 0xff, 0x80, 60, 16000, &move)) {
            assert(move.x == 1 && move.y == 0);
            right += move.x;
            moves++;
        }
    assert(right == 95 && moves == 95 && pointer.x > 0 && pointer.x < 65536);
    /* Left is the mirror image: the fraction rounds towards zero both ways. */
    pointer = (PwWinePointer){ 0, 0 };
    for (int i = 0; i < 100; i++)
        if (pw_wine_pointer_step(&pointer, 0x01, 0x80, 60, 16000, &move)) left += move.x;
    assert(left == -95 && pointer.x < 0 && pointer.x > -65536);
    assert(!pw_wine_pointer_step(NULL, 0xff, 0x80, 1, 1, &move) && !pw_wine_pointer_step(&pointer, 0, 0, 1, 1, NULL));
}

static void test_pad(void)
{
    PwPadPs5 pad;
    PwWinePad xinput;

    memset(&pad, 0, sizeof(pad));
    pad.left_stick = pad.right_stick = (PwPadPs5Stick){ 0x80, 0x80 };
    /* No pad, or a disconnected one: nothing, and a neutral state. */
    memset(&xinput, 0x5a, sizeof(xinput));
    assert(pw_wine_game_pad(&pad, &xinput) == 0);
    assert(!xinput.connected && !xinput.buttons && !xinput.thumb_lx && !xinput.left_trigger);
    assert(pw_wine_game_pad(NULL, &xinput) == 0 && pw_wine_game_pad(&pad, NULL) == 0);
    memset(&xinput, 0x5a, sizeof(xinput));
    assert(pw_wine_game_pad(&pad, &xinput) == 0);
    assert(!xinput.connected && !xinput.buttons && !xinput.thumb_lx && !xinput.left_trigger);

    /* The system has it (intercepted): still connected, idle, whatever
     * the last buttons and sticks were. */
    pad.intercepted = 1;
    pad.core.previous_buttons = 0x4000u | 0x100000u;
    pad.left_stick = (PwPadPs5Stick){ 0, 0 };
    pad.l2 = 200;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.connected == 1);
    assert(!xinput.buttons && !xinput.thumb_lx && !xinput.thumb_ly && !xinput.left_trigger);
    pad.intercepted = 0;
    pad.core.previous_buttons = 0;
    pad.left_stick = (PwPadPs5Stick){ 0x80, 0x80 };
    pad.l2 = 0;
    assert(pw_wine_game_pad(&pad, &xinput) == 0 && !xinput.connected);

    /* Centred and released. */
    pad.core.connected = 1;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.connected == 1 && xinput.packet == 0);
    assert(!xinput.buttons && !xinput.left_trigger && !xinput.right_trigger);
    assert(!xinput.thumb_lx && !xinput.thumb_ly && !xinput.thumb_rx && !xinput.thumb_ry);

    /* Each DualSense button, alone, as its XInput bit. */
    static const struct { uint32_t dualsense; uint16_t xinput; } buttons[] = {
        { 0x4000u, 0x1000u /* cross: A */ }, { 0x2000u, 0x2000u /* circle: B */ },
        { 0x8000u, 0x4000u /* square: X */ }, { 0x1000u, 0x8000u /* triangle: Y */ },
        { 0x400u, 0x0100u /* l1 */ }, { 0x800u, 0x0200u /* r1 */ },
        { 0x2u, 0x0040u /* l3 */ }, { 0x4u, 0x0080u /* r3 */ },
        { 0x10u, 0x0001u /* up */ }, { 0x40u, 0x0002u /* down */ },
        { 0x80u, 0x0004u /* left */ }, { 0x20u, 0x0008u /* right */ },
        { 0x8u, 0x0010u /* options: start */ }, { 0x1u, 0x0020u /* create: back */ },
        { 0x100000u, 0x0400u /* touchpad, right half: guide */ },
    };
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
        pad.core.previous_buttons = buttons[i].dualsense;
        assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.buttons == buttons[i].xinput);
    }
    /* The touchpad's left half is Back, beside Create's or alone. */
    pad.touch_left = 1;
    pad.core.previous_buttons = 0x100000u;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.buttons == 0x0020u);
    pad.core.previous_buttons = 0x100000u | 0x1u | 0x8u;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.buttons == (0x0020u | 0x0010u));
    pad.touch_left = 0;
    pad.core.previous_buttons = 0x100000u | 0x1u;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.buttons == (0x0400u | 0x0020u));
    pad.touch_left = 1;
    pad.core.previous_buttons = 0;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && !xinput.buttons);
    pad.touch_left = 0;
    /* L2/R2 are analog triggers, not buttons; unknown bits are dropped. */
    pad.core.previous_buttons = 0x100u | 0x200u | 0x80000000u;
    pad.l2 = 1;
    pad.r2 = 255;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && !xinput.buttons);
    assert(xinput.left_trigger == 1 && xinput.right_trigger == 255);
    pad.core.previous_buttons = 0x4000u | 0x8u | 0x10u;
    assert(pw_wine_game_pad(&pad, &xinput) == 1 && xinput.buttons == (0x1000u | 0x0010u | 0x0001u));

    /* Sticks: full reach both ways, centre 0, y up. */
    pad.left_stick = (PwPadPs5Stick){ 0x00, 0x00 };     /* left, up */
    pad.right_stick = (PwPadPs5Stick){ 0xff, 0xff };    /* right, down */
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(xinput.thumb_lx == -32768 && xinput.thumb_ly == 32767);
    assert(xinput.thumb_rx == 32767 && xinput.thumb_ry == -32768);
    pad.left_stick = (PwPadPs5Stick){ 0x81, 0x7f };     /* a step right, a step up */
    pad.right_stick = (PwPadPs5Stick){ 0x7f, 0x81 };
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(xinput.thumb_lx == 32767 / 127 && xinput.thumb_ly == 32767 / 128);
    assert(xinput.thumb_rx == -32768 / 128 && xinput.thumb_ry == -32768 / 127);
    pad.left_stick = (PwPadPs5Stick){ 0xc0, 0x40 };     /* halfway right and up */
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(xinput.thumb_lx == 64 * 32767 / 127 && xinput.thumb_ly == 64 * 32767 / 128);
}

/* The DualSense as a PlayStation controller: the gamepad without the
 * touchpad's Back/Guide halves, and its extras beside it. */
static void test_game_pad_playstation(void)
{
    PwPadPs5 pad;
    PwWinePad xinput;
    PwWinePadExtra extra;

    memset(&pad, 0, sizeof(pad));
    pad.left_stick = pad.right_stick = (PwPadPs5Stick){ 0x80, 0x80 };
    memset(&extra, 0x5a, sizeof(extra));
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 0 && !xinput.connected);
    assert(!extra.buttons && !extra.touching && !extra.touch_x && !extra.touch_y);
    assert(pw_wine_game_pad_playstation(NULL, &xinput, &extra) == 0 && !extra.buttons);
    assert(pw_wine_game_pad_playstation(&pad, NULL, &extra) == 0);
    assert(pw_wine_game_pad_playstation(&pad, &xinput, NULL) == 0);

    /* A click is the touchpad button wherever it began, Create is Share
     * (and still XInput's Back, which the bus ignores). */
    pad.core.connected = 1;
    pad.core.previous_buttons = 0x100000u;
    for (int left = 0; left < 2; left++) {
        pad.touch_left = (unsigned)left;
        assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1 && xinput.connected);
        assert(!xinput.buttons && extra.buttons == PW_WINE_PAD_TOUCHPAD);
    }
    pad.core.previous_buttons = 0x1u | 0x4000u;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1);
    assert(xinput.buttons == (0x0020u | 0x1000u) && extra.buttons == PW_WINE_PAD_SHARE);
    pad.core.previous_buttons = 0x1u | 0x100000u;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1);
    assert(xinput.buttons == 0x0020u && extra.buttons == (PW_WINE_PAD_SHARE | PW_WINE_PAD_TOUCHPAD));

    /* The finger where it is; during a held click without one, where the
     * click began; with neither, none. */
    pad.core.previous_buttons = 0;
    pad.finger_down = 1;
    pad.finger_count = 2;
    pad.finger_x = 1900;
    pad.finger_y = 1070;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1);
    assert(!extra.buttons && extra.touching == 1 && extra.touch_x == 1900 && extra.touch_y == 1070);
    pad.finger_down = 0;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1 && !extra.touching);
    pad.core.previous_buttons = 0x100000u;
    pad.touch_held = 1;
    pad.touch_from = PW_PAD_PS5_TOUCH_FROM_EARLIER;
    pad.touch_x = 12;
    pad.touch_y = 34;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1);
    assert(extra.touching == 1 && extra.touch_x == 12 && extra.touch_y == 34);
    pad.touch_from = PW_PAD_PS5_TOUCH_FROM_NONE;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1);
    assert(extra.buttons == PW_WINE_PAD_TOUCHPAD && !extra.touching);

    /* While the system has the pad: connected, neutral extras too. */
    pad.intercepted = 1;
    pad.finger_down = 1;
    pad.core.previous_buttons = 0x100000u | 0x1u;
    assert(pw_wine_game_pad_playstation(&pad, &xinput, &extra) == 1 && xinput.connected && !xinput.buttons);
    assert(!extra.buttons && !extra.touching);
}

/* A button bound to a key or a mouse button sends only that: the game's
 * controller doesn't have it as well. none and unbound buttons stay. */
static void test_pad_unbound(void)
{
    static const char touch_text[] = "[input]\nmode = playstation\ntouchpad = mouse_left\ncreate = escape\n";
    PwGameInput input, touch;
    PwPadPs5 pad, unbound;
    PwWinePad xinput;
    PwWinePadExtra extra;

    pw_game_input_init(&input);
    assert(pw_game_input_parse((const uint8_t *)preset_text, sizeof(preset_text) - 1, &input) == PW_OK);
    assert(pw_wine_bound_buttons(&input) == (L1 | R1 | CROSS | L2 | R2));
    assert(pw_wine_bound_buttons(NULL) == 0);

    memset(&pad, 0, sizeof(pad));
    pad.core.connected = 1;
    pad.left_stick = pad.right_stick = (PwPadPs5Stick){ 0x80, 0x80 };
    pad.core.previous_buttons = CROSS | CIRCLE | SQUARE | L1 | R1 | L2 | R2;
    pad.core.pressed_edges = CROSS | CIRCLE;
    pad.core.released_edges = L1 | SQUARE;
    pad.l2 = 200;
    pad.r2 = 255;
    pad.right_stick.x = 0xff;
    pw_wine_pad_unbound(&pad, &input, &unbound);
    assert(unbound.core.previous_buttons == (CIRCLE | SQUARE));
    assert(unbound.core.pressed_edges == CIRCLE && unbound.core.released_edges == SQUARE);
    assert(unbound.l2 == 0 && unbound.r2 == 0 && unbound.right_stick.x == 0xff && unbound.core.connected);
    /* the pad itself is untouched: its edges still send the keys */
    assert(pad.core.previous_buttons == (CROSS | CIRCLE | SQUARE | L1 | R1 | L2 | R2) && pad.l2 == 200);
    /* Cross sends Space, not A as well; Circle (unbound) is B, Square (none) X. */
    assert(pw_wine_game_pad(&unbound, &xinput) == 1);
    assert(xinput.buttons == (0x2000u | 0x4000u) && !xinput.left_trigger && !xinput.right_trigger);
    assert(xinput.thumb_rx == 32767);
    assert(pw_wine_game_pad_playstation(&unbound, &xinput, &extra) == 1);
    assert(xinput.buttons == (0x2000u | 0x4000u) && !xinput.left_trigger && !xinput.right_trigger);

    /* Only the bound trigger rests: R2 alone bound, L2 keeps its travel. */
    static const char r2_text[] = "[input]\nmode = xinput\nr2 = mouse_left\n";
    PwGameInput r2_only;
    pw_game_input_init(&r2_only);
    assert(pw_game_input_parse((const uint8_t *)r2_text, sizeof(r2_text) - 1, &r2_only) == PW_OK);
    pw_wine_pad_unbound(&pad, &r2_only, &unbound);
    assert(unbound.l2 == 200 && unbound.r2 == 0);
    assert(unbound.core.previous_buttons == (CROSS | CIRCLE | SQUARE | L1 | R1 | L2));
    assert(pw_wine_game_pad(&unbound, &xinput) == 1 && xinput.left_trigger == 200 && !xinput.right_trigger);

    /* With nothing bound the pad is the controller as it was. */
    pw_game_input_init(&touch);
    for (int none = 0; none < 2; none++) {
        pw_wine_pad_unbound(&pad, none ? NULL : &touch, &unbound);
        assert(unbound.core.previous_buttons == pad.core.previous_buttons);
        assert(unbound.core.pressed_edges == pad.core.pressed_edges);
        assert(unbound.core.released_edges == pad.core.released_edges);
        assert(unbound.l2 == 200 && unbound.r2 == 255 && unbound.right_stick.x == 0xff);
        assert(pw_wine_game_pad(&unbound, &xinput) == 1);
        assert(xinput.buttons == (0x1000u | 0x2000u | 0x4000u | 0x0100u | 0x0200u));
        assert(xinput.left_trigger == 200 && xinput.right_trigger == 255);
    }

    /* A bound touchpad is neither Back nor Guide, nor the DualShock 4's
     * click, and a bound Create is neither Back nor Share; the finger on
     * the touchpad stays. */
    assert(pw_game_input_parse((const uint8_t *)touch_text, sizeof(touch_text) - 1, &touch) == PW_OK);
    pad.core.previous_buttons = 0x100000u | 0x1u | CROSS;
    pad.core.pressed_edges = pad.core.released_edges = 0;
    pad.l2 = pad.r2 = 0;
    pad.finger_down = 1;
    pad.finger_x = 300;
    pad.finger_y = 400;
    for (int left = 0; left < 2; left++) {
        pad.touch_left = (unsigned)left;
        pw_wine_pad_unbound(&pad, &touch, &unbound);
        assert(pw_wine_game_pad(&unbound, &xinput) == 1 && xinput.buttons == 0x1000u);
    }
    assert(pw_wine_game_pad_playstation(&unbound, &xinput, &extra) == 1 && xinput.buttons == 0x1000u);
    assert(!extra.buttons && extra.touching && extra.touch_x == 300 && extra.touch_y == 400);

    pw_wine_pad_unbound(NULL, &input, &unbound);   /* nothing to copy, no crash */
    pw_wine_pad_unbound(&pad, &input, NULL);
}

/* Controller 0 is there, idle, until the title's controller first comes;
 * then it is the controller, and goes when it goes. */
static void test_pad_until_first(void)
{
    PwPadPs5 pad;
    PwWinePad xinput;
    PwWinePadExtra extra;
    int arrived = 0;

    memset(&pad, 0, sizeof(pad));
    memset(&xinput, 0x5a, sizeof(xinput));
    memset(&extra, 0x5a, sizeof(extra));
    assert(pw_wine_pad_until_first(&pad, 0, &arrived, &xinput, &extra) == 1 && !arrived);
    assert(xinput.connected == 1 && !xinput.buttons && !xinput.thumb_lx && !xinput.left_trigger);
    assert(!extra.buttons && !extra.touching);
    memset(&xinput, 0x5a, sizeof(xinput));
    assert(pw_wine_pad_until_first(&pad, 0, &arrived, &xinput, NULL) == 1 && xinput.connected == 1 && !xinput.buttons);
    /* No read: the same until something is known. */
    assert(pw_wine_pad_until_first(NULL, 0, &arrived, &xinput, &extra) == 1 && !arrived);
    /* While the system has a pad that was never connected, its state. */
    pad.intercepted = 1;
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(pw_wine_pad_until_first(&pad, 1, &arrived, &xinput, NULL) == 1 && !arrived && xinput.connected == 1);
    pad.intercepted = 0;

    /* It comes: its own state, untouched. */
    pad.core.connected = 1;
    pad.core.previous_buttons = 0x4000u;   /* Cross */
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(pw_wine_pad_until_first(&pad, 1, &arrived, &xinput, NULL) == 1 && arrived);
    assert(xinput.buttons == 0x1000u);
    /* It goes: gone, and it stays gone. */
    pad.core.connected = 0;
    assert(pw_wine_game_pad(&pad, &xinput) == 0);
    assert(pw_wine_pad_until_first(&pad, 0, &arrived, &xinput, &extra) == 0 && !xinput.connected);
    assert(pw_wine_pad_until_first(NULL, 0, &arrived, &xinput, &extra) == 0);

    /* Without the caller's state: as given. */
    assert(pw_wine_pad_until_first(&pad, 0, NULL, &xinput, NULL) == 0);
    assert(pw_wine_pad_until_first(&pad, 1, &arrived, NULL, NULL) == 1);
}

/* A script build's controller added to the DualSense's. */
static void test_rumble_level(void)
{
    assert(pw_wine_rumble_level(0, 100) == 0);
    assert(pw_wine_rumble_level(65535, 100) == 255);
    assert(pw_wine_rumble_level(65535, 50) == 127);
    assert(pw_wine_rumble_level(65535, 0) == 0);
    assert(pw_wine_rumble_level(0x8000, 100) == 0x80);
    assert(pw_wine_rumble_level(0x10000, 100) == 255);   /* never wraps */
    assert(pw_wine_rumble_level(65535, 101) == 255);
}

static void test_script_pad(void)
{
    PwPadPs5 pad;
    PwWinePad xinput;
    PwScriptPad script = { 0 };

    memset(&pad, 0, sizeof(pad));
    pad.core.connected = 1;
    pad.core.previous_buttons = 0x2000u;                /* circle: B */
    pad.left_stick = (PwPadPs5Stick){ 0xff, 0x80 };     /* full right */
    pad.right_stick = (PwPadPs5Stick){ 0x80, 0x00 };    /* full up */
    pad.r2 = 200;

    /* Nothing scripted: the real controller as it is. */
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(pw_wine_script_pad(&xinput, 1, &script, 1) == 1);
    assert(xinput.buttons == 0x2000u && xinput.thumb_lx == 32767 && xinput.thumb_ly == 0 &&
           xinput.thumb_ry == 32767 && xinput.right_trigger == 200);

    /* Buttons join; a stick held off centre replaces the real one, and
     * only that stick. */
    script.buttons = 0x1000u | 0x2000u;                 /* A, and B both ways */
    script.stick[0][0] = -16000;
    script.stick[0][1] = 0;
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(pw_wine_script_pad(&xinput, 1, &script, 1) == 1);
    assert(xinput.connected == 1 && xinput.buttons == 0x3000u);
    assert(xinput.thumb_lx == -16000 && xinput.thumb_ly == 0);
    assert(xinput.thumb_rx == 0 && xinput.thumb_ry == 32767 && xinput.right_trigger == 200);
    script.stick[0][0] = 0;
    script.stick[1][1] = -1;                            /* any off-centre value counts */
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(pw_wine_script_pad(&xinput, 1, &script, 1) == 1);
    assert(xinput.thumb_lx == 32767 && xinput.thumb_rx == 0 && xinput.thumb_ry == -1);

    /* No DualSense: the script's controller alone, still connected while it
     * holds nothing. */
    pad.core.connected = 0;
    memset(&script, 0, sizeof(script));
    assert(pw_wine_game_pad(&pad, &xinput) == 0);
    assert(pw_wine_script_pad(&xinput, 0, &script, 1) == 1);
    assert(xinput.connected == 1 && !xinput.buttons && !xinput.thumb_lx && !xinput.right_trigger);
    script.buttons = 0x0010u;
    memset(&xinput, 0x5a, sizeof(xinput));              /* stale: cleared when not connected */
    assert(pw_wine_script_pad(&xinput, 0, &script, 1) == 1);
    assert(xinput.buttons == 0x0010u && !xinput.thumb_lx && !xinput.left_trigger && !xinput.packet);

    /* A macro without pad events leaves controller 0 to the DualSense. */
    assert(pw_wine_script_pad(&xinput, 0, &script, 0) == 0 && !xinput.connected && !xinput.buttons);
    pad.core.connected = 1;
    assert(pw_wine_game_pad(&pad, &xinput) == 1);
    assert(pw_wine_script_pad(&xinput, 1, &script, 0) == 1 && xinput.buttons == 0x2000u);
    assert(pw_wine_script_pad(&xinput, 1, NULL, 1) == 1 && xinput.buttons == 0x2000u);
    assert(pw_wine_script_pad(NULL, 1, &script, 1) == 0);

    /* From a parsed macro, through the scripted controller, to XInput. */
    {
        static PwScriptInputEvent storage[4];
        static const char macro[] = "0 pad a 1\n0 stick l 0 32767\n";
        PwScriptInput in;
        size_t bad;
        uint16_t changed = 0;

        memset(&script, 0, sizeof(script));
        assert(pw_script_input_parse(macro, sizeof(macro) - 1, storage, 4, &in, &bad) == PW_OK);
        for (size_t i = 0; i < in.count; i++) assert(pw_script_pad_apply(&script, &in.events[i], &changed) == 1);
        pad.core.connected = 0;
        assert(pw_wine_game_pad(&pad, &xinput) == 0);
        assert(pw_wine_script_pad(&xinput, 0, &script, in.pad_events != 0) == 1);
        assert(xinput.buttons == 0x1000u && xinput.thumb_lx == 0 && xinput.thumb_ly == 32767);
    }
}

/* keyboard_stick: one stick drives the four direction keys. Deadzone 25 of
 * 127 counts gives a threshold of 31, with five counts of hysteresis once a
 * direction is held, and a release is emitted before the opposite press. */
static void test_keyboard_stick(void)
{
    PwWineKeyboardStick state = { 0 };
    PwWineInput out[4];
    PwGameInput in;

    pw_game_input_init(&in);
    in.keyboard_stick = PW_GAME_STICK_LEFT;
    in.stick_deadzone = 25;                       /* threshold 31 */

    /* Centred: nothing held, nothing emitted. */
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 0x80, 1, &state, out, 4) == 0);
    assert(state.held == 0);

    /* Inside the dead zone stays silent; past it presses the up key (W). */
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 128 - 31, 1, &state, out, 4) == 0);
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 0x00, 1, &state, out, 4) == 1);
    assert(out[0].type == PW_WINE_INPUT_KEY && out[0].code == 'W' && out[0].down == 1);

    /* Hysteresis: held needs only threshold-5 to stay down, so a value that
     * would not have pressed it does not release it either. */
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 128 - 28, 1, &state, out, 4) == 0);
    assert(state.held != 0);

    /* Reversing emits the release before the opposite press, so the title
     * never sees both directions held in one tick. */
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 0xff, 1, &state, out, 4) == 2);
    assert(out[0].code == 'W' && out[0].down == 0);
    assert(out[1].code == 'S' && out[1].down == 1);

    /* A disconnected pad releases what it was holding. */
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 0xff, 0, &state, out, 4) == 1);
    assert(out[0].code == 'S' && out[0].down == 0 && state.held == 0);

    /* Without the setting the stick drives no keys at all. */
    in.keyboard_stick = PW_GAME_STICK_NONE;
    assert(pw_wine_keyboard_stick_step(&in, 0x80, 0x00, 1, &state, out, 4) == 0);

    /* Both axes at once, and the refusals. */
    in.keyboard_stick = PW_GAME_STICK_LEFT;
    assert(pw_wine_keyboard_stick_step(&in, 0x00, 0x00, 1, &state, out, 4) == 2);
    assert(!pw_wine_keyboard_stick_step(NULL, 0, 0, 1, &state, out, 4));
    assert(!pw_wine_keyboard_stick_step(&in, 0, 0, 1, NULL, out, 4));
    assert(!pw_wine_keyboard_stick_step(&in, 0, 0, 1, &state, NULL, 4));
}

/* A queue with room for a few events, as Wine's input queue when it is full. */
static PwWineInput queued[16];
static size_t queued_count, queue_room;
static int post_into_queue(const PwWineInput *event)
{
    if (queued_count >= queue_room) return -1;
    queued[queued_count++] = *event;
    return 0;
}

/* A queue that Wine drains right after it refused one. */
static int refusals;
static int post_after_refusal(const PwWineInput *event)
{
    if (refusals) {
        refusals--;
        return -1;
    }
    return post_into_queue(event);
}

/* A release the full queue refuses is posted again before anything else,
 * so a combination's modifier does not stay down in Wine. */
static void test_backlog(void)
{
    PwWineBacklog backlog = { .count = 0 };
    size_t refused;
    const PwWineInput up[] = { { PW_WINE_INPUT_KEY, 'A', 0, 0, 0 }, { PW_WINE_INPUT_KEY, 0x11, 0, 0, 0 } };
    const PwWineInput later[] = { { PW_WINE_INPUT_MOUSE_MOVE, 0, 3, 4, 0 }, { PW_WINE_INPUT_KEY, 0x11, 0, 0, 1 },
                                  { PW_WINE_INPUT_KEY, 0x11, 0, 0, 0 }, { PW_WINE_INPUT_MOUSE_BUTTON, 1, 0, 0, 0 } };

    /* one slot: A comes up, Ctrl waits */
    queued_count = 0;
    queue_room = 1;
    assert(pw_wine_post_inputs(&backlog, up, 2, post_into_queue, &refused) == 1 && refused == 1);
    assert(queued[0].code == 'A' && backlog.count == 1 && backlog.events[0].code == 0x11);
    /* still full: the move and Ctrl's press are dropped, and nothing passes
     * the waiting release; Ctrl's release is kept once, the button's too */
    queued_count = 0;
    queue_room = 0;
    assert(pw_wine_post_inputs(&backlog, later, 4, post_into_queue, &refused) == 0 && refused == 4);
    assert(backlog.count == 2 && backlog.events[0].code == 0x11 && backlog.events[1].type == PW_WINE_INPUT_MOUSE_BUTTON);
    /* room again: the waiting ones first, then what is new */
    queue_room = 16;
    assert(pw_wine_post_inputs(&backlog, up, 1, post_into_queue, &refused) == 3 && refused == 0);
    assert(!backlog.count && queued_count == 3 && queued[0].code == 0x11 && !queued[0].down &&
           queued[1].type == PW_WINE_INPUT_MOUSE_BUTTON && queued[2].code == 'A');
    /* the queue drains between the refused retry and what is new: the new
     * press must not overtake the release still waiting */
    queued_count = 0;
    queue_room = 1;
    assert(pw_wine_post_inputs(&backlog, up, 2, post_into_queue, &refused) == 1 && backlog.count == 1);
    queued_count = 0;
    refusals = 1;
    assert(pw_wine_post_inputs(&backlog, &later[1], 1, post_after_refusal, &refused) == 0 && refused == 1);
    assert(!queued_count && backlog.count == 1 && backlog.events[0].code == 0x11 && !backlog.events[0].down);
    assert(pw_wine_post_inputs(&backlog, NULL, 0, post_into_queue, &refused) == 1 && !backlog.count);
    /* with nothing new it still tries the backlog */
    queued_count = 0;
    queue_room = 0;
    assert(pw_wine_post_inputs(&backlog, up, 2, post_into_queue, &refused) == 0 && backlog.count == 2);
    queue_room = 16;
    assert(pw_wine_post_inputs(&backlog, NULL, 0, post_into_queue, &refused) == 2 && !backlog.count && refused == 0);
}

static void expect_key(const PwWineInput *e, uint32_t vk, uint32_t down)
{
    assert(e->type == PW_WINE_INPUT_KEY && e->code == vk && e->down == down && !e->x && !e->y);
}

static void test_dialog_keys(void)
{
    PwWineInput out[16];

    /* nothing pressed, or a button a dialog does not take (Square, Options) */
    assert(pw_wine_dialog_keys(0, out, 16) == 0);
    assert(pw_wine_dialog_keys(0x8000u | 0x8u, out, 16) == 0);
    assert(pw_wine_dialog_keys(0x4000u, NULL, 16) == 0);
    /* Cross: Enter, down then up */
    assert(pw_wine_dialog_keys(0x4000u, out, 16) == 2);
    expect_key(&out[0], 0x0d, 1);
    expect_key(&out[1], 0x0d, 0);
    /* Circle: Escape */
    assert(pw_wine_dialog_keys(0x2000u, out, 16) == 2);
    expect_key(&out[0], 0x1b, 1);
    expect_key(&out[1], 0x1b, 0);
    /* right and down: Tab; left and up: Shift+Tab, Shift around the Tab */
    assert(pw_wine_dialog_keys(0x20u, out, 16) == 2 && out[0].code == 0x09 && out[1].code == 0x09);
    assert(pw_wine_dialog_keys(0x40u, out, 16) == 2 && out[0].code == 0x09);
    assert(pw_wine_dialog_keys(0x80u, out, 16) == 4);
    expect_key(&out[0], 0x10, 1);
    expect_key(&out[1], 0x09, 1);
    expect_key(&out[2], 0x09, 0);
    expect_key(&out[3], 0x10, 0);
    assert(pw_wine_dialog_keys(0x10u, out, 16) == 4 && out[1].code == 0x09 && out[0].code == 0x10);
    /* several at once, in order: Cross, Circle, then the D-pad */
    assert(pw_wine_dialog_keys(0x4000u | 0x2000u | 0x80u, out, 16) == 8);
    expect_key(&out[0], 0x0d, 1);
    expect_key(&out[2], 0x1b, 1);
    expect_key(&out[4], 0x10, 1);
    expect_key(&out[7], 0x10, 0);
    /* the mask is exactly the buttons that send keys */
    assert(pw_wine_dialog_keys(PW_WINE_DIALOG_BUTTONS, out, 16) == 16);
    assert(pw_wine_dialog_keys(~PW_WINE_DIALOG_BUTTONS, out, 16) == 0);
    /* no room for a whole key: none of it */
    assert(pw_wine_dialog_keys(0x4000u, out, 1) == 0);
    assert(pw_wine_dialog_keys(0x4000u | 0x80u, out, 5) == 2);
    assert(pw_wine_dialog_keys(0x80u, out, 3) == 0);
}

int main(void)
{
    test_frames();
    test_large_frames(PW_PRESENT_SCALE_FIT);
    test_large_frames(PW_PRESENT_SCALE_INTEGER);
    test_large_frames(PW_PRESENT_SCALE_STRETCH);
    test_threads();
    test_inputs();
    test_pointer();
    test_pointer_fraction();
    test_keyboard_stick();
    test_pad();
    test_rumble_level();
    test_game_pad_playstation();
    test_pad_unbound();
    test_pad_until_first();
    test_script_pad();
    test_backlog();
    test_dialog_keys();
    printf("wine display passed: frame box copy, newest frame, refusals, concurrent put/take, "
           "profile bindings to keys and mouse buttons, stick pointer, a stick driving the direction keys, resized frames, "
           "DualSense as XInput, bound buttons off the controller, scripted controller added to it, "
           "refused releases posted again\n");
    return 0;
}
