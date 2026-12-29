/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_wine_display.h"
#include <string.h>

int pw_wine_frame_box_init(PwWineFrameBox *box, uint8_t *storage, size_t bytes,
                           uint32_t screen_width, uint32_t screen_height, int scaling)
{
    if (!box || !storage || !screen_width || !screen_height ||
        bytes / 4u / screen_width < screen_height) return -1;
    memset(box, 0, sizeof(*box));
    if (pthread_mutex_init(&box->lock, NULL)) return -1;
    box->pixels = storage;
    box->capacity = bytes;
    box->screen_width = screen_width;
    box->screen_height = screen_height;
    box->scaling = scaling;
    return 0;
}

void pw_wine_frame_box_destroy(PwWineFrameBox *box)
{
    if (!box || !box->pixels) return;
    pthread_mutex_destroy(&box->lock);
    box->pixels = NULL;
}

/* The frame at the size it has on the screen, nearest neighbour, as the
 * scanout's scaler picks its pixels: showing it is then a plain copy. */
static void keep_reduced(PwWineFrameBox *box, const PwPresentFrame *frame,
                         const PwPresentPlacement *shown)
{
    uint8_t *out = box->pixels;

    for (uint32_t y = 0; y < shown->shown_height; y++) {
        const uint8_t *source = frame->pixels +
            (size_t)((uint64_t)y * frame->height / shown->shown_height) * frame->stride;

        /* Column floor(x * width / shown_width), stepped without dividing. */
        for (uint32_t x = 0, column = 0, remainder = 0; x < shown->shown_width; x++, out += 4) {
            memcpy(out, source + (size_t)column * 4u, 4);
            remainder += frame->width;
            while (remainder >= shown->shown_width) {
                remainder -= shown->shown_width;
                column++;
            }
        }
    }
}

int pw_wine_frame_box_put(PwWineFrameBox *box, const void *bgra, uint32_t width,
                          uint32_t height, uint32_t stride)
{
    const PwPresentFrame frame = { bgra, width, height, stride, PW_PRESENT_BGRX8 };
    PwPresentPlacement shown = { .shown_width = width, .shown_height = height };
    size_t row, bytes;

    if (!box || !box->pixels) return -1;
    row = (size_t)width * 4u;
    bytes = row * height;
    pthread_mutex_lock(&box->lock);
    if (!bgra || !width || !height || stride < row || bytes / height != row ||
        (bytes > box->capacity &&
         pw_present_scale_placement(&frame, box->scaling == PW_PRESENT_SCALE_STRETCH ?
                                    PW_PRESENT_SCALE_STRETCH : PW_PRESENT_SCALE_FIT,
                                    box->screen_width, box->screen_height, &shown) != PW_OK)) {
        if (!box->rejected++) {
            box->rejected_width = width;
            box->rejected_height = height;
        }
        pthread_mutex_unlock(&box->lock);
        return -1;
    }
    if (bytes > box->capacity) keep_reduced(box, &frame, &shown);
    else for (uint32_t y = 0; y < height; y++)
        memcpy(box->pixels + y * row, (const uint8_t *)bgra + (size_t)y * stride, row);
    box->width = shown.shown_width;
    box->height = shown.shown_height;
    box->source_width = width;
    box->source_height = height;
    box->sequence++;
    pthread_mutex_unlock(&box->lock);
    return 0;
}

int pw_wine_frame_box_take(PwWineFrameBox *box, uint64_t *seen, uint8_t *out,
                           size_t capacity, PwPresentView *view)
{
    size_t bytes;
    int status = 0;

    if (!box || !box->pixels || !seen || !out || !view) return -1;
    pthread_mutex_lock(&box->lock);
    if (box->sequence != *seen) {
        bytes = (size_t)box->width * 4u * box->height;
        if (bytes > capacity) status = -1;
        else {
            memcpy(out, box->pixels, bytes);
            view->pixels = out;
            view->width = box->width;
            view->height = box->height;
            view->stride = box->width * 4u;
            view->bytes = (uint32_t)bytes;
            *seen = box->sequence;
            status = 1;
        }
    }
    pthread_mutex_unlock(&box->lock);
    return status;
}

void pw_wine_frame_box_stats(PwWineFrameBox *box, PwWineFrameStats *stats)
{
    memset(stats, 0, sizeof(*stats));
    if (!box || !box->pixels) return;
    pthread_mutex_lock(&box->lock);
    *stats = (PwWineFrameStats){ box->sequence, box->rejected, box->width, box->height,
                                 box->source_width, box->source_height,
                                 box->rejected_width, box->rejected_height };
    pthread_mutex_unlock(&box->lock);
}

static size_t add_edges(const PwGameInput *input, uint32_t edges, uint32_t down,
                        PwWineInput *out, size_t used, size_t max)
{
    for (size_t i = 0; i < PW_GAME_BUTTON_COUNT && used < max; i++) {
        const PwGameBinding *b = &input->bindings[i];
        if (!(edges & b->mask) || (b->kind != PW_GAME_BIND_KEY && b->kind != PW_GAME_BIND_MOUSE))
            continue;
        out[used].type = b->kind == PW_GAME_BIND_KEY ? PW_WINE_INPUT_KEY : PW_WINE_INPUT_MOUSE_BUTTON;
        out[used].code = b->code;
        out[used].x = out[used].y = 0;
        out[used].down = down;
        used++;
    }
    return used;
}

size_t pw_wine_game_inputs(const PwGameInput *input, uint32_t pressed, uint32_t released,
                           PwWineInput *out, size_t max)
{
    size_t used;

    if (!input || !out) return 0;
    used = add_edges(input, released, 0, out, 0, max);
    return add_edges(input, pressed, 1, out, used, max);
}

size_t pw_wine_dialog_keys(uint32_t pressed, PwWineInput *out, size_t max)
{
    enum { VK_TAB = 0x09, VK_RETURN = 0x0d, VK_SHIFT = 0x10, VK_ESCAPE = 0x1b };
    static const struct { uint32_t button; uint8_t key, shift; } keys[] = {
        { 0x4000u, VK_RETURN, 0 },  /* Cross */
        { 0x2000u, VK_ESCAPE, 0 },  /* Circle */
        { 0x20u, VK_TAB, 0 },       /* right */
        { 0x40u, VK_TAB, 0 },       /* down */
        { 0x80u, VK_TAB, 1 },       /* left */
        { 0x10u, VK_TAB, 1 },       /* up */
    };
    size_t used = 0;

    if (!out) return 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const size_t need = keys[i].shift ? 4 : 2;

        if (!(pressed & keys[i].button)) continue;
        if (max - used < need) break;
        if (keys[i].shift) out[used++] = (PwWineInput){ PW_WINE_INPUT_KEY, VK_SHIFT, 0, 0, 1 };
        out[used++] = (PwWineInput){ PW_WINE_INPUT_KEY, keys[i].key, 0, 0, 1 };
        out[used++] = (PwWineInput){ PW_WINE_INPUT_KEY, keys[i].key, 0, 0, 0 };
        if (keys[i].shift) out[used++] = (PwWineInput){ PW_WINE_INPUT_KEY, VK_SHIFT, 0, 0, 0 };
    }
    return used;
}

enum { KEY_STICK_UP = 1u << 0, KEY_STICK_DOWN = 1u << 1,
       KEY_STICK_LEFT = 1u << 2, KEY_STICK_RIGHT = 1u << 3 };

static int stick_direction(uint8_t value, int negative, int was_held, unsigned deadzone)
{
    /* Five raw stick counts of hysteresis keep a noisy axis from tapping the
     * key repeatedly at the edge of its dead zone. */
    int threshold = (int)(127u * deadzone / 100u);
    int delta = (int)value - 128;
    if (negative) return delta < -(threshold - (was_held ? 5 : 0));
    return delta > threshold - (was_held ? 5 : 0);
}

size_t pw_wine_keyboard_stick_step(const PwGameInput *input, uint8_t stick_x, uint8_t stick_y,
                                  int connected, PwWineKeyboardStick *state,
                                  PwWineInput *out, size_t max)
{
    static const uint8_t bits[4] = { KEY_STICK_UP, KEY_STICK_DOWN, KEY_STICK_LEFT, KEY_STICK_RIGHT };
    uint8_t wanted = 0, previous;
    size_t used = 0;

    if (!input || !state || !out) return 0;
    previous = state->held;
    if (connected && input->keyboard_stick != PW_GAME_STICK_NONE) {
        if (stick_direction(stick_y, 1, !!(previous & KEY_STICK_UP), input->stick_deadzone))
            wanted |= KEY_STICK_UP;
        if (stick_direction(stick_y, 0, !!(previous & KEY_STICK_DOWN), input->stick_deadzone))
            wanted |= KEY_STICK_DOWN;
        if (stick_direction(stick_x, 1, !!(previous & KEY_STICK_LEFT), input->stick_deadzone))
            wanted |= KEY_STICK_LEFT;
        if (stick_direction(stick_x, 0, !!(previous & KEY_STICK_RIGHT), input->stick_deadzone))
            wanted |= KEY_STICK_RIGHT;
    }
    /* Release first so a direct direction reversal cannot momentarily hold
     * both keys. The caller reserves room for all four transitions. */
    for (size_t i = 0; i < 4 && used < max; i++) {
        if ((previous & bits[i]) && !(wanted & bits[i]))
            out[used++] = (PwWineInput){ PW_WINE_INPUT_KEY, input->stick_keys[i], 0, 0, 0 };
    }
    for (size_t i = 0; i < 4 && used < max; i++) {
        if (!(previous & bits[i]) && (wanted & bits[i]))
            out[used++] = (PwWineInput){ PW_WINE_INPUT_KEY, input->stick_keys[i], 0, 0, 1 };
    }
    state->held = wanted;
    return used;
}

uint32_t pw_wine_bound_buttons(const PwGameInput *input)
{
    uint32_t bound = 0;

    if (!input) return 0;
    for (size_t i = 0; i < PW_GAME_BUTTON_COUNT; i++)
        if (input->bindings[i].kind == PW_GAME_BIND_KEY || input->bindings[i].kind == PW_GAME_BIND_MOUSE)
            bound |= input->bindings[i].mask;
    return bound;
}

void pw_wine_pad_unbound(const PwPadPs5 *pad, const PwGameInput *input, PwPadPs5 *out)
{
    uint32_t bound;

    if (!pad || !out) return;
    *out = *pad;
    bound = pw_wine_bound_buttons(input);
    out->core.previous_buttons &= ~bound;
    out->core.pressed_edges &= ~bound;
    out->core.released_edges &= ~bound;
    /* L2 and R2 reach the controller as their analog triggers. */
    if (bound & 0x100u) out->l2 = 0;
    if (bound & 0x200u) out->r2 = 0;
}

static const struct { uint32_t dualsense; uint16_t xinput; } pad_buttons[] = {
    { 0x4000u, 0x1000u }, { 0x2000u, 0x2000u }, { 0x8000u, 0x4000u }, { 0x1000u, 0x8000u },
    { 0x400u, 0x0100u }, { 0x800u, 0x0200u }, { 0x2u, 0x0040u }, { 0x4u, 0x0080u },
    { 0x10u, 0x0001u }, { 0x40u, 0x0002u }, { 0x80u, 0x0004u }, { 0x20u, 0x0008u },
    { 0x8u, 0x0010u }, { 0x1u, 0x0020u },
};

/* One stick axis (0..255, 0x80 centred) as XInput's -32768..32767, centre
 * 0; up is 0 on the DualSense and positive in XInput. */
static int16_t pad_axis(uint8_t raw, int up)
{
    int32_t d = up ? 0x80 - (int32_t)raw : (int32_t)raw - 0x80;   /* -127..128 or -128..127 */
    int32_t reach = d < 0 ? (up ? 127 : 128) : (up ? 128 : 127);
    return (int16_t)(d * (d < 0 ? 32768 : 32767) / reach);
}

/* The gamepad; with split, a touchpad click is Back or Guide by its half. */
static int game_pad(const PwPadPs5 *pad, PwWinePad *out, int split)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!pad) return 0;
    /* While the system overlay has the pad, the game keeps it, neutral, as a
     * PS5 game does (and Windows under the Game Bar): a game that pauses on
     * a lost controller would pause at every PS press. A disconnected pad is
     * gone, and the driver tells the game's windows (patch 0984). */
    if (!pad->core.connected && !pad->intercepted) return 0;
    out->connected = 1;
    if (pad->intercepted) return 1;
    for (size_t i = 0; i < sizeof(pad_buttons) / sizeof(pad_buttons[0]); i++)
        if (pad->core.previous_buttons & pad_buttons[i].dualsense) out->buttons |= pad_buttons[i].xinput;
    /* The touchpad is two buttons: Back on its left half, so Select needs
     * no Create (the system's capture button), Guide on its right. */
    if (split && (pad->core.previous_buttons & PW_PAD_PS5_TOUCHPAD))
        out->buttons |= pad->touch_left ? 0x0020u : 0x0400u;
    out->left_trigger = pad->l2;
    out->right_trigger = pad->r2;
    out->thumb_lx = pad_axis(pad->left_stick.x, 0);
    out->thumb_ly = pad_axis(pad->left_stick.y, 1);
    out->thumb_rx = pad_axis(pad->right_stick.x, 0);
    out->thumb_ry = pad_axis(pad->right_stick.y, 1);
    return 1;
}

uint8_t pw_wine_rumble_level(uint32_t speed, uint32_t percent)
{
    if (speed > 0xffffu) speed = 0xffffu;
    if (percent > PW_GAME_RUMBLE_MAX) percent = PW_GAME_RUMBLE_MAX;
    return (uint8_t)((speed >> 8) * percent / PW_GAME_RUMBLE_MAX);
}

int pw_wine_game_pad(const PwPadPs5 *pad, PwWinePad *out)
{
    return game_pad(pad, out, 1);
}

int pw_wine_game_pad_playstation(const PwPadPs5 *pad, PwWinePad *out, PwWinePadExtra *extra)
{
    int connected;

    if (!out || !extra) return 0;
    memset(extra, 0, sizeof(*extra));
    connected = game_pad(pad, out, 0);
    if (!connected || pad->intercepted) return connected;
    if (pad->core.previous_buttons & PW_PAD_PS5_TOUCHPAD) extra->buttons |= PW_WINE_PAD_TOUCHPAD;
    if (pad->core.previous_buttons & PW_PAD_PS5_CREATE) extra->buttons |= PW_WINE_PAD_SHARE;
    /* The finger where it is; a click's sample can come without one, and
     * then the finger stays where the click began. */
    if (pad->finger_down) {
        extra->touching = 1;
        extra->touch_x = pad->finger_x;
        extra->touch_y = pad->finger_y;
    } else if (pad->touch_held && pad->touch_from != PW_PAD_PS5_TOUCH_FROM_NONE) {
        extra->touching = 1;
        extra->touch_x = pad->touch_x;
        extra->touch_y = pad->touch_y;
    }
    return 1;
}

int pw_wine_pad_until_first(const PwPadPs5 *pad, int connected, int *arrived, PwWinePad *out,
                            PwWinePadExtra *extra)
{
    if (!arrived || !out) return connected ? 1 : 0;
    if (pad && pad->core.connected) *arrived = 1;
    if (connected || *arrived) return connected ? 1 : 0;
    memset(out, 0, sizeof(*out));
    out->connected = 1;
    if (extra) memset(extra, 0, sizeof(*extra));
    return 1;
}

int pw_wine_script_pad(PwWinePad *pad, int connected, const PwScriptPad *script, int scripted)
{
    if (!pad) return 0;
    if (!connected) memset(pad, 0, sizeof(*pad));
    if (!script || !scripted) return connected ? 1 : 0;
    pad->connected = 1;
    pad->buttons |= script->buttons;
    if (script->stick[0][0] || script->stick[0][1]) {
        pad->thumb_lx = script->stick[0][0];
        pad->thumb_ly = script->stick[0][1];
    }
    if (script->stick[1][0] || script->stick[1][1]) {
        pad->thumb_rx = script->stick[1][0];
        pad->thumb_ry = script->stick[1][1];
    }
    return 1;
}

/* Signed 1/65536-pixel travel of one axis, on the input map's own curve. */
static int64_t travel(uint8_t stick, uint32_t speed, uint32_t elapsed_us)
{
    return pw_input_map_travel((int32_t)stick - 0x80, PW_WINE_POINTER_DEADZONE, 0, PW_GAME_CURVE_SQUARED, speed,
                               elapsed_us);
}

int pw_wine_pointer_step(PwWinePointer *pointer, uint8_t stick_x, uint8_t stick_y,
                         uint32_t speed, uint32_t elapsed_us, PwWineInput *out)
{
    int64_t dx, dy;

    if (!pointer || !out) return 0;
    pointer->x += travel(stick_x, speed, elapsed_us);
    pointer->y += travel(stick_y, speed, elapsed_us);
    /* whole pixels, towards zero, so both directions keep their fraction */
    dx = pointer->x / 65536;
    dy = pointer->y / 65536;
    if (!dx && !dy) return 0;
    pointer->x -= dx * 65536;
    pointer->y -= dy * 65536;
    *out = (PwWineInput){ PW_WINE_INPUT_MOUSE_MOVE, 0, (int32_t)dx, (int32_t)dy, 0 };
    return 1;
}

static void map_sample(const PwPadPs5 *pad, PwInputMapSample *sample)
{
    memset(sample, 0, sizeof(*sample));
    if (!pad) return;
    sample->held = pad->core.previous_buttons;
    sample->pressed = pad->core.pressed_edges;
    sample->released = pad->core.released_edges;
    sample->lx = pad->left_stick.x;
    sample->ly = pad->left_stick.y;
    sample->rx = pad->right_stick.x;
    sample->ry = pad->right_stick.y;
    sample->l2 = pad->l2;
    sample->r2 = pad->r2;
    if (pad->pull_count && pad->pull_count <= PW_PAD_PS5_BATCH && pad->pulls[0][pad->pull_count - 1] == pad->l2 &&
        pad->pulls[1][pad->pull_count - 1] == pad->r2) {
        sample->pulls[0] = pad->pulls[0];
        sample->pulls[1] = pad->pulls[1];
        sample->pull_count = pad->pull_count;
    }
    sample->touch_left = pad->touch_left != 0;
    sample->touch_fingers = pad->touch_fingers;
    sample->active = pad->core.connected && !pad->intercepted;
}

static size_t map_events(const PwInputMapEvent *events, size_t count, PwWineInput *out)
{
    for (size_t i = 0; i < count; i++)
        out[i] = (PwWineInput){ events[i].type, events[i].code, events[i].x, events[i].y, events[i].down };
    return count;
}

size_t pw_wine_input_map(PwInputMapState *state, const PwGameInput *input, const PwPadPs5 *seen,
                         uint32_t tick_us, int dualshock, PwPadPs5 *mapped, PwWineInput *out, size_t max)
{
    PwInputMapEvent events[PW_INPUT_MAP_EVENT_MAX];
    PwInputMapSample sample;
    PwInputMapPad pad;
    size_t count;

    if (!state || !input || !seen || !mapped || !out) return 0;
    map_sample(seen, &sample);
    count = pw_input_map_tick(state, &input->map, input->mode, &sample, tick_us, &pad, events,
                              max < PW_INPUT_MAP_EVENT_MAX ? max : PW_INPUT_MAP_EVENT_MAX);
    *mapped = *seen;
    /* In xinput mode the touchpad's bit is Guide, which a DualShock 4 has not. */
    if (dualshock && input->mode != PW_GAME_INPUT_PLAYSTATION) pad.buttons &= ~(uint32_t)PW_PAD_PS5_TOUCHPAD;
    mapped->core.previous_buttons = pad.buttons;
    mapped->core.pressed_edges = mapped->core.released_edges = 0;
    mapped->touch_left = (unsigned)pad.touch_left;
    mapped->left_stick.x = pad.lx;
    mapped->left_stick.y = pad.ly;
    mapped->right_stick.x = pad.rx;
    mapped->right_stick.y = pad.ry;
    mapped->l2 = pad.l2;
    mapped->r2 = pad.r2;
    mapped->pull_count = 0;
    return map_events(events, count, out);
}

size_t pw_wine_input_map_release(PwInputMapState *state, const PwGameInput *input, const PwPadPs5 *pad,
                                 PwWineInput *out, size_t max)
{
    PwInputMapEvent events[PW_INPUT_MAP_EVENT_MAX];
    PwInputMapSample sample;
    size_t count;

    if (!state || !input || !out) return 0;
    map_sample(pad, &sample);
    count = pw_input_map_release(state, &input->map, input->mode, pad ? &sample : NULL, events,
                                 max < PW_INPUT_MAP_EVENT_MAX ? max : PW_INPUT_MAP_EVENT_MAX);
    return map_events(events, count, out);
}

static int is_release(const PwWineInput *event)
{
    return (event->type == PW_WINE_INPUT_KEY || event->type == PW_WINE_INPUT_MOUSE_BUTTON) && !event->down;
}

size_t pw_wine_post_inputs(PwWineBacklog *backlog, const PwWineInput *events, size_t count,
                           int (*post)(const PwWineInput *), size_t *refused)
{
    size_t posted, sent = 0, dropped = 0, waiting;

    if (!backlog || !post) return 0;
    if (!events) count = 0;
    while (sent < backlog->count && post(&backlog->events[sent]) == 0) sent++;
    posted = sent;
    memmove(backlog->events, backlog->events + sent, (backlog->count - sent) * sizeof(backlog->events[0]));
    backlog->count -= sent;
    waiting = backlog->count != 0;
    for (size_t i = 0; i < count; i++) {
        const PwWineInput *event = &events[i];
        size_t k;

        if (!waiting && post(event) == 0) {
            posted++;
            continue;
        }
        waiting = 1;
        dropped++;
        if (!is_release(event)) continue;
        for (k = 0; k < backlog->count; k++)
            if (backlog->events[k].type == event->type && backlog->events[k].code == event->code) break;
        if (k == backlog->count && backlog->count < PW_WINE_BACKLOG) backlog->events[backlog->count++] = *event;
    }
    if (refused) *refused = dropped;
    return posted;
}
