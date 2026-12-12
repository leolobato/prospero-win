/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_game_profile.h"
#include <string.h>

enum { SET_MODE = 1u << 0, SET_MOUSE = 1u << 1, SET_SPEED = 1u << 2, SET_PRESET = 1u << 3,
       SET_PLAYER2 = 1u << 4, SET_RUMBLE = 1u << 5, SET_KEYBOARD_STICK = 1u << 6,
       SET_STICK_DEADZONE = 1u << 7 };
/* keyboard_stick names the stick that drives the four direction keys; the
 * keys themselves are stick_up/down/left/right, defaulting to WASD. */
enum { STICK_UP = 1u << 0, STICK_DOWN = 1u << 1, STICK_LEFT = 1u << 2, STICK_RIGHT = 1u << 3 };

/* DualSense buttons in PW_GAME_BUTTON order, with their scePadRead bits. */
static const struct { const char *name; uint32_t mask; } buttons[PW_GAME_BUTTON_COUNT] = {
    { "cross", 0x4000u }, { "circle", 0x2000u }, { "square", 0x8000u }, { "triangle", 0x1000u },
    { "l1", 0x400u }, { "r1", 0x800u }, { "l2", 0x100u }, { "r2", 0x200u },
    { "l3", 0x2u }, { "r3", 0x4u }, { "up", 0x10u }, { "down", 0x40u },
    { "left", 0x80u }, { "right", 0x20u }, { "options", 0x8u }, { "create", 0x1u },
    { "touchpad", 0x100000u },
};

/* Windows virtual keys by name. */
static const struct { const char *name; uint16_t vk; } keys[] = {
    { "space", 0x20 }, { "enter", 0x0d }, { "escape", 0x1b }, { "tab", 0x09 },
    { "backspace", 0x08 }, { "shift", 0x10 }, { "ctrl", 0x11 }, { "alt", 0x12 },
    { "pause", 0x13 }, { "pageup", 0x21 }, { "pagedown", 0x22 }, { "end", 0x23 },
    { "home", 0x24 }, { "left", 0x25 }, { "up", 0x26 }, { "right", 0x27 }, { "down", 0x28 },
    { "insert", 0x2d }, { "delete", 0x2e }, { "semicolon", 0xba }, { "equals", 0xbb },
    { "comma", 0xbc }, { "minus", 0xbd }, { "period", 0xbe }, { "slash", 0xbf },
    { "backquote", 0xc0 }, { "lbracket", 0xdb }, { "backslash", 0xdc }, { "rbracket", 0xdd },
    { "quote", 0xde },
};

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

/* Case-insensitive match of [text, text+length) against a NUL-terminated word. */
static int is(const uint8_t *text, size_t length, const char *word)
{
    size_t n = strlen(word);

    if (n != length) return 0;
    for (size_t i = 0; i < n; i++) if (lower((char)text[i]) != word[i]) return 0;
    return 1;
}

static void trim(const uint8_t **begin, const uint8_t **end)
{
    while (*begin < *end && (**begin == ' ' || **begin == '\t')) ++*begin;
    while (*end > *begin && ((*end)[-1] == ' ' || (*end)[-1] == '\t')) --*end;
}

static int number(const uint8_t *text, size_t length, uint32_t *out)
{
    uint64_t value = 0;

    if (!length || length > 9) return PW_ERR_MALFORMED;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9') return PW_ERR_MALFORMED;
        value = value * 10u + (uint64_t)(text[i] - '0');
    }
    *out = (uint32_t)value;
    return PW_OK;
}

static int hex_digit(uint8_t c)
{
    c = (uint8_t)lower((char)c);
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* A key name, a letter, a digit, f1-f24, vk:0xNN, mouse_* or none. */
static int binding(const uint8_t *v, size_t n, PwGameBinding *out)
{
    if (is(v, n, "none")) { out->kind = PW_GAME_BIND_NONE; out->code = 0; return PW_OK; }
    if (is(v, n, "mouse_left") || is(v, n, "mouse_right") || is(v, n, "mouse_middle")) {
        out->kind = PW_GAME_BIND_MOUSE;
        out->code = is(v, n, "mouse_left") ? 0 : is(v, n, "mouse_right") ? 1 : 2;
        return PW_OK;
    }
    out->kind = PW_GAME_BIND_KEY;
    if (n == 1) {
        char c = lower((char)v[0]);
        if (c >= 'a' && c <= 'z') { out->code = (uint16_t)(c - 'a' + 'A'); return PW_OK; }
        if (c >= '0' && c <= '9') { out->code = (uint16_t)c; return PW_OK; }
        return PW_ERR_UNSUPPORTED;
    }
    if ((n == 2 || n == 3) && lower((char)v[0]) == 'f') {
        uint32_t f;
        if (number(v + 1, n - 1, &f) == PW_OK && f >= 1 && f <= 24) {
            out->code = (uint16_t)(0x70 + f - 1);
            return PW_OK;
        }
        return PW_ERR_UNSUPPORTED;
    }
    if (n == 7 && is(v, 5, "vk:0x")) {
        int high = hex_digit(v[5]), low = hex_digit(v[6]);
        if (high < 0 || low < 0 || !(high | low)) return PW_ERR_UNSUPPORTED;
        out->code = (uint16_t)(high * 16 + low);
        return PW_OK;
    }
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (is(v, n, keys[i].name)) { out->code = keys[i].vk; return PW_OK; }
    return PW_ERR_UNSUPPORTED;
}

/* A preset's name: the file name under input/ without .input. */
static int preset_name(char *out, size_t capacity, const uint8_t *v, size_t n)
{
    if (!n || n >= capacity) return PW_ERR_MALFORMED;
    for (size_t i = 0; i < n; i++) {
        char c = (char)v[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return PW_ERR_MALFORMED;
        out[i] = c;
    }
    out[n] = 0;
    return PW_OK;
}

/* The four stick directions as profile keys; defaults are WASD. */
static const struct { const char *name; unsigned index, bit; } stick_key_names[] = {
    { "stick_up", 0, STICK_UP }, { "stick_down", 1, STICK_DOWN },
    { "stick_left", 2, STICK_LEFT }, { "stick_right", 3, STICK_RIGHT },
};


/* ---- The input map (docs/INPUT_MAP.md) ---------------------------------
 * Strict, as the grammar says: names and values in lower case, numbers
 * without a leading zero, no space inside a value, each line once. */

static int same(const uint8_t *text, size_t length, const char *name);

/* map->seen bits: the map line, the inputs, the thresholds, the sticks and
 * each stick's tuning lines. */
enum { MAP_SEEN_ON = 0, MAP_SEEN_INPUT = 1, MAP_SEEN_THRESHOLD = MAP_SEEN_INPUT + PW_GAME_MAP_INPUTS,
       MAP_SEEN_STICK = MAP_SEEN_THRESHOLD + 2, MAP_SEEN_TUNING = MAP_SEEN_STICK + PW_GAME_MAP_STICKS };
enum { TUNE_DEADZONE, TUNE_OUTER, TUNE_CURVE, TUNE_SPEED, TUNE_INVERT_X, TUNE_INVERT_Y, TUNE_KEYS, TUNE_COUNT };
/* and a mode, rumble or player2 line not written as the map writes it, for
 * a map = 1 that comes after it */
enum { MAP_SEEN_LOOSE = 63 };
_Static_assert(MAP_SEEN_TUNING + PW_GAME_MAP_STICKS * TUNE_COUNT <= MAP_SEEN_LOOSE, "map seen bits");

static const char *const map_inputs[PW_GAME_MAP_INPUTS] = {
    "cross", "circle", "square", "triangle", "l1", "r1", "l2", "r2", "l3", "r3",
    "up", "down", "left", "right", "options", "create", "touchpad_left", "touchpad_right",
};
static const char *const map_pads[PW_GAME_PAD_COUNT] = {
    "a", "b", "x", "y", "lb", "rb", "lt", "rt", "ls", "rs", "dpad_up", "dpad_down", "dpad_left",
    "dpad_right", "start", "back", "guide", "touchpad",
};
static const char *const map_mice[] = { "left", "right", "middle", "back", "forward", "wheel_up", "wheel_down" };
static const char *const map_sticks[PW_GAME_MAP_STICKS] = { "left_stick", "right_stick" };
static const char *const map_tunings[TUNE_COUNT] = { "deadzone", "outer", "curve", "speed", "invert_x",
                                                     "invert_y", "keys" };

/* Key names beyond a letter, a digit and f1-f24; modifiers in their
 * written order first, so a combination's order can be checked. */
enum { MAP_MODIFIERS = 11 };
static const struct { const char *name; uint8_t vk; } map_keys[] = {
    { "ctrl", 0x11 }, { "lctrl", 0xa2 }, { "rctrl", 0xa3 }, { "shift", 0x10 }, { "lshift", 0xa0 },
    { "rshift", 0xa1 }, { "alt", 0x12 }, { "lalt", 0xa4 }, { "ralt", 0xa5 }, { "lwin", 0x5b }, { "rwin", 0x5c },
    { "space", 0x20 }, { "enter", 0x0d }, { "escape", 0x1b }, { "tab", 0x09 }, { "backspace", 0x08 },
    { "capslock", 0x14 }, { "pause", 0x13 }, { "printscreen", 0x2c }, { "scrolllock", 0x91 },
    { "numlock", 0x90 }, { "insert", 0x2d }, { "delete", 0x2e }, { "home", 0x24 }, { "end", 0x23 },
    { "pageup", 0x21 }, { "pagedown", 0x22 }, { "up", 0x26 }, { "down", 0x28 }, { "left", 0x25 },
    { "right", 0x27 }, { "apps", 0x5d },
    { "semicolon", 0xba }, { "equals", 0xbb }, { "comma", 0xbc }, { "minus", 0xbd }, { "period", 0xbe },
    { "slash", 0xbf }, { "backquote", 0xc0 }, { "lbracket", 0xdb }, { "backslash", 0xdc },
    { "rbracket", 0xdd }, { "quote", 0xde },
    { "num0", 0x60 }, { "num1", 0x61 }, { "num2", 0x62 }, { "num3", 0x63 }, { "num4", 0x64 },
    { "num5", 0x65 }, { "num6", 0x66 }, { "num7", 0x67 }, { "num8", 0x68 }, { "num9", 0x69 },
    { "multiply", 0x6a }, { "add", 0x6b }, { "subtract", 0x6d }, { "decimal", 0x6e }, { "divide", 0x6f },
};

/* Whether a virtual key has a name of its own, which vk:0xNN may not stand in for. */
static int map_named(uint32_t vk)
{
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || (vk >= 0x70 && vk <= 0x87)) return 1;
    for (size_t i = 0; i < sizeof(map_keys) / sizeof(map_keys[0]); i++)
        if (map_keys[i].vk == vk) return 1;
    return 0;
}

/* The modifier rank of a virtual key (0..MAP_MODIFIERS-1), or -1. */
static int map_modifier(uint8_t vk)
{
    for (int i = 0; i < MAP_MODIFIERS; i++)
        if (map_keys[i].vk == vk) return i;
    return -1;
}

/* A whole number in [min, max], written without a leading zero. */
static int map_number(const uint8_t *v, size_t n, uint32_t min, uint32_t max, uint32_t *out)
{
    uint32_t value = 0;

    if (!n || n > 5 || (n > 1 && v[0] == '0')) return PW_ERR_MALFORMED;
    for (size_t i = 0; i < n; i++) {
        if (v[i] < '0' || v[i] > '9') return PW_ERR_MALFORMED;
        value = value * 10u + (uint32_t)(v[i] - '0');
    }
    if (value < min || value > max) return PW_ERR_MALFORMED;
    *out = value;
    return PW_OK;
}

static int map_lower_hex(uint8_t c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* One key name: its virtual key, or 0 when it is none of them. */
static uint8_t map_key(const uint8_t *v, size_t n)
{
    if (n == 1 && ((v[0] >= 'a' && v[0] <= 'z') || (v[0] >= '0' && v[0] <= '9')))
        return (uint8_t)(v[0] >= 'a' ? v[0] - 'a' + 'A' : v[0]);
    if ((n == 2 || n == 3) && v[0] == 'f') {
        uint32_t f = 0;
        if (map_number(v + 1, n - 1, 1, 24, &f) == PW_OK) return (uint8_t)(0x70 + f - 1);
        return 0;
    }
    if (n == 7 && !memcmp(v, "vk:0x", 5)) {
        int high = map_lower_hex(v[5]), low = map_lower_hex(v[6]);
        uint32_t vk = (uint32_t)(high * 16 + low);
        if (high < 0 || low < 0 || !vk || map_named(vk)) return 0;
        return (uint8_t)vk;
    }
    for (size_t i = 0; i < sizeof(map_keys) / sizeof(map_keys[0]); i++)
        if (same(v, n, map_keys[i].name)) return map_keys[i].vk;
    return 0;
}

/* key:<name>[+<name>...]: 1 to 4 names, each once, modifiers first in their
 * order, then the other keys. */
static int map_combo(const uint8_t *v, size_t n, PwGameMapTarget *out)
{
    int rank = -1, others = 0;
    size_t start = 0;

    out->count = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && v[i] != '+') continue;
        uint8_t vk = map_key(v + start, i - start);
        int modifier;
        if (!vk || out->count == PW_GAME_MAP_COMBO) return PW_ERR_MALFORMED;
        for (size_t k = 0; k < out->count; k++)
            if (out->keys[k] == vk) return PW_ERR_MALFORMED;
        modifier = map_modifier(vk);
        if (modifier >= 0) {
            if (others || modifier <= rank) return PW_ERR_MALFORMED;
            rank = modifier;
        } else {
            others = 1;
        }
        out->keys[out->count++] = vk;
        start = i + 1;
    }
    return PW_OK;
}

static int map_target(const uint8_t *v, size_t n, PwGameMapTarget *out)
{
    memset(out, 0, sizeof(*out));
    if (same(v, n, "none")) { out->kind = PW_GAME_MAP_NONE; return PW_OK; }
    if (n > 4 && !memcmp(v, "pad:", 4)) {
        for (size_t i = 0; i < PW_GAME_PAD_COUNT; i++)
            if (same(v + 4, n - 4, map_pads[i])) {
                out->kind = PW_GAME_MAP_PAD;
                out->code = (uint8_t)i;
                return PW_OK;
            }
        return PW_ERR_UNSUPPORTED;
    }
    if (n > 6 && !memcmp(v, "mouse:", 6)) {
        for (size_t i = 0; i < sizeof(map_mice) / sizeof(map_mice[0]); i++)
            if (same(v + 6, n - 6, map_mice[i])) {
                out->kind = PW_GAME_MAP_MOUSE;
                out->code = (uint8_t)i;
                return PW_OK;
            }
        return PW_ERR_UNSUPPORTED;
    }
    if (n > 4 && !memcmp(v, "key:", 4)) {
        out->kind = PW_GAME_MAP_KEYS;
        return map_combo(v + 4, n - 4, out);
    }
    return PW_ERR_UNSUPPORTED;
}

/* <stick>_keys = up,down,left,right: four key names or none, a name once. */
static int map_stick_keys(const uint8_t *v, size_t n, uint8_t keys[4])
{
    size_t start = 0, count = 0;

    for (size_t i = 0; i <= n; i++) {
        if (i < n && v[i] != ',') continue;
        if (count == 4) return PW_ERR_MALFORMED;
        if (same(v + start, i - start, "none")) {
            keys[count] = 0;
        } else {
            uint8_t vk = map_key(v + start, i - start);
            if (!vk) return PW_ERR_MALFORMED;
            for (size_t k = 0; k < count; k++)
                if (keys[k] == vk) return PW_ERR_MALFORMED;
            keys[count] = vk;
        }
        count++;
        start = i + 1;
    }
    return count == 4 ? PW_OK : PW_ERR_MALFORMED;
}

static int map_true(const uint8_t *v, size_t n, uint8_t *out)
{
    if (same(v, n, "true")) *out = 1;
    else if (same(v, n, "false")) *out = 0;
    else return PW_ERR_UNSUPPORTED;
    return PW_OK;
}

/* A line of the map after map = 1. */
static int map_field(PwGameMap *map, const uint8_t *key, size_t key_length, const uint8_t *v, size_t n)
{
    uint64_t bit = 0;
    int status = PW_ERR_UNSUPPORTED;

    for (size_t i = 0; i < PW_GAME_MAP_INPUTS && !bit; i++) {
        if (!same(key, key_length, map_inputs[i])) continue;
        bit = 1ull << (MAP_SEEN_INPUT + i);
        if (map->seen & bit) return PW_ERR_MALFORMED;
        status = map_target(v, n, &map->inputs[i]);
    }
    for (size_t t = 0; t < 2 && !bit; t++) {
        if (!same(key, key_length, t ? "r2_threshold" : "l2_threshold")) continue;
        uint32_t threshold = 0;
        bit = 1ull << (MAP_SEEN_THRESHOLD + t);
        if (map->seen & bit) return PW_ERR_MALFORMED;
        status = map_number(v, n, 5, 100, &threshold);
        map->threshold[t] = (uint8_t)threshold;
    }
    for (size_t s = 0; s < PW_GAME_MAP_STICKS && !bit; s++) {
        const size_t name = strlen(map_sticks[s]);
        PwGameMapStick *stick = &map->stick[s];

        if (same(key, key_length, map_sticks[s])) {
            static const char *const modes[] = { NULL, "pad:left_stick", "pad:right_stick", "pad:dpad", "keys",
                                                 "mouse", "wheel", "none" };
            bit = 1ull << (MAP_SEEN_STICK + s);
            if (map->seen & bit) return PW_ERR_MALFORMED;
            for (size_t m = 1; m < sizeof(modes) / sizeof(modes[0]); m++)
                if (same(v, n, modes[m])) { stick->mode = (uint8_t)m; status = PW_OK; }
            break;
        }
        if (key_length <= name + 1 || memcmp(key, map_sticks[s], name) || key[name] != '_') continue;
        for (size_t t = 0; t < TUNE_COUNT && !bit; t++) {
            uint32_t value = 0;
            if (!same(key + name + 1, key_length - name - 1, map_tunings[t])) continue;
            bit = 1ull << (MAP_SEEN_TUNING + s * TUNE_COUNT + t);
            if (map->seen & bit) return PW_ERR_MALFORMED;
            switch (t) {
            case TUNE_DEADZONE:
                status = map_number(v, n, 0, 90, &value);
                stick->deadzone = (uint8_t)value;
                break;
            case TUNE_OUTER:
                status = map_number(v, n, 0, 50, &value);
                stick->outer = (uint8_t)value;
                break;
            case TUNE_CURVE:
                status = same(v, n, "linear") ? (stick->curve = PW_GAME_CURVE_LINEAR, PW_OK) :
                         same(v, n, "squared") ? (stick->curve = PW_GAME_CURVE_SQUARED, PW_OK) :
                         same(v, n, "cubed") ? (stick->curve = PW_GAME_CURVE_CUBED, PW_OK) : PW_ERR_UNSUPPORTED;
                break;
            case TUNE_SPEED:
                /* the mode decides the top (mouse 20000, wheel 100), once it is known */
                status = map_number(v, n, 1, PW_GAME_MOUSE_SPEED_MAX, &value);
                stick->speed = value;
                break;
            case TUNE_INVERT_X: status = map_true(v, n, &stick->invert_x); break;
            case TUNE_INVERT_Y: status = map_true(v, n, &stick->invert_y); break;
            default: status = map_stick_keys(v, n, stick->keys); break;
            }
        }
    }
    if (!bit) return PW_ERR_UNSUPPORTED;
    map->seen |= bit;
    return status;
}

/* Once the section is read: the tuning lines against their stick's mode,
 * thresholds against their trigger's target, and every missing value set to
 * its default. */
static int map_finish(PwGameMap *map)
{
    /* which tuning lines each mode takes, by PwGameStickMode */
    static const uint8_t takes[] = {
        [PW_GAME_STICK_MODE_PAD_LEFT] = 1u << TUNE_DEADZONE | 1u << TUNE_OUTER | 1u << TUNE_CURVE |
                                        1u << TUNE_INVERT_X | 1u << TUNE_INVERT_Y,
        [PW_GAME_STICK_MODE_PAD_RIGHT] = 1u << TUNE_DEADZONE | 1u << TUNE_OUTER | 1u << TUNE_CURVE |
                                         1u << TUNE_INVERT_X | 1u << TUNE_INVERT_Y,
        [PW_GAME_STICK_MODE_DPAD] = 1u << TUNE_DEADZONE | 1u << TUNE_INVERT_X | 1u << TUNE_INVERT_Y,
        [PW_GAME_STICK_MODE_KEYS] = 1u << TUNE_DEADZONE | 1u << TUNE_INVERT_X | 1u << TUNE_INVERT_Y |
                                    1u << TUNE_KEYS,
        [PW_GAME_STICK_MODE_MOUSE] = 1u << TUNE_DEADZONE | 1u << TUNE_OUTER | 1u << TUNE_CURVE |
                                     1u << TUNE_SPEED | 1u << TUNE_INVERT_X | 1u << TUNE_INVERT_Y,
        [PW_GAME_STICK_MODE_WHEEL] = 1u << TUNE_DEADZONE | 1u << TUNE_OUTER | 1u << TUNE_CURVE |
                                     1u << TUNE_SPEED | 1u << TUNE_INVERT_Y,
        [PW_GAME_STICK_MODE_NONE] = 0,
    };

    for (size_t t = 0; t < 2; t++) {
        const PwGameMapTarget *target = &map->inputs[PW_GAME_MAP_L2 + t];
        if (!(map->seen & (1ull << (MAP_SEEN_THRESHOLD + t)))) continue;
        if (target->kind == PW_GAME_MAP_DEFAULT || target->kind == PW_GAME_MAP_NONE ||
            (target->kind == PW_GAME_MAP_PAD && (target->code == PW_GAME_PAD_LT || target->code == PW_GAME_PAD_RT)))
            return PW_ERR_MALFORMED;
    }
    for (size_t s = 0; s < PW_GAME_MAP_STICKS; s++) {
        PwGameMapStick *stick = &map->stick[s];
        uint32_t lines = (uint32_t)(map->seen >> (MAP_SEEN_TUNING + s * TUNE_COUNT)) & ((1u << TUNE_COUNT) - 1u);
        int pad, keyed;

        if (stick->mode == PW_GAME_STICK_MODE_DEFAULT)
            stick->mode = s ? PW_GAME_STICK_MODE_PAD_RIGHT : PW_GAME_STICK_MODE_PAD_LEFT;
        if (lines & ~(uint32_t)takes[stick->mode]) return PW_ERR_MALFORMED;
        pad = stick->mode == PW_GAME_STICK_MODE_PAD_LEFT || stick->mode == PW_GAME_STICK_MODE_PAD_RIGHT;
        keyed = stick->mode == PW_GAME_STICK_MODE_DPAD || stick->mode == PW_GAME_STICK_MODE_KEYS;
        if (stick->mode == PW_GAME_STICK_MODE_KEYS && !(lines & (1u << TUNE_KEYS))) return PW_ERR_MALFORMED;
        if (!(lines & (1u << TUNE_DEADZONE))) stick->deadzone = pad ? 0 : keyed ? 40 : 16;
        if (keyed && stick->deadzone < 10) return PW_ERR_MALFORMED;
        if (!(lines & (1u << TUNE_CURVE))) stick->curve = pad ? PW_GAME_CURVE_LINEAR : PW_GAME_CURVE_SQUARED;
        if (!(lines & (1u << TUNE_SPEED)))
            stick->speed = stick->mode == PW_GAME_STICK_MODE_MOUSE ? PW_GAME_MOUSE_SPEED_DEFAULT :
                           stick->mode == PW_GAME_STICK_MODE_WHEEL ? 10 : 0;
        if (stick->mode == PW_GAME_STICK_MODE_WHEEL && stick->speed > 100) return PW_ERR_MALFORMED;
        if ((uint32_t)stick->deadzone + stick->outer > 90) return PW_ERR_MALFORMED;
        if (stick->mode == PW_GAME_STICK_MODE_NONE) memset(stick->keys, 0, sizeof(stick->keys));
    }
    return PW_OK;
}

PwGameMapTarget pw_game_map_target(const PwGameMap *map, size_t input, PwGameInputMode mode)
{
    static const uint8_t own[PW_GAME_MAP_INPUTS] = {
        PW_GAME_PAD_A, PW_GAME_PAD_B, PW_GAME_PAD_X, PW_GAME_PAD_Y, PW_GAME_PAD_LB, PW_GAME_PAD_RB,
        PW_GAME_PAD_LT, PW_GAME_PAD_RT, PW_GAME_PAD_LS, PW_GAME_PAD_RS, PW_GAME_PAD_DPAD_UP,
        PW_GAME_PAD_DPAD_DOWN, PW_GAME_PAD_DPAD_LEFT, PW_GAME_PAD_DPAD_RIGHT, PW_GAME_PAD_START,
        PW_GAME_PAD_BACK, PW_GAME_PAD_BACK, PW_GAME_PAD_GUIDE,
    };
    PwGameMapTarget target = { PW_GAME_MAP_NONE, 0, 0, { 0 } };

    if (!map || input >= PW_GAME_MAP_INPUTS) return target;
    if (map->inputs[input].kind != PW_GAME_MAP_DEFAULT) return map->inputs[input];
    target.kind = PW_GAME_MAP_PAD;
    target.code = own[input];
    /* the touchpad's halves are its click on a DualShock 4 */
    if (mode == PW_GAME_INPUT_PLAYSTATION &&
        (input == PW_GAME_MAP_TOUCHPAD_LEFT || input == PW_GAME_MAP_TOUCHPAD_RIGHT))
        target.code = PW_GAME_PAD_TOUCHPAD;
    return target;
}

/* A mode, rumble or player2 line as the map's grammar has it: key and
 * value in lower case, a number without a leading zero. */
static int map_shared_line(const uint8_t *key, size_t key_length, const uint8_t *v, size_t n)
{
    if (!same(key, key_length, "mode") && !same(key, key_length, "rumble") && !same(key, key_length, "player2"))
        return 0;
    for (size_t i = 0; i < n; i++)
        if (v[i] >= 'A' && v[i] <= 'Z') return 0;
    return !(same(key, key_length, "rumble") && n > 1 && v[0] == '0');
}

static int input_field(PwGameInput *input, const uint8_t *key, size_t key_length,
                       const uint8_t *v, size_t n, int allow_preset, int allow_map)
{
    const int shared = is(key, key_length, "mode") || is(key, key_length, "rumble") || is(key, key_length, "player2");

    /* mode, rumble and player2 keep their meaning with map = 1, written as
     * strictly as the map's own lines, before map = 1 as well as after */
    if (shared && !map_shared_line(key, key_length, v, n)) {
        if (input->map.on) return PW_ERR_MALFORMED;
        input->map.seen |= 1ull << MAP_SEEN_LOOSE;
    }
    /* map = 1: in the profile's own [input] or [launcher], before any
     * button line, preset, mouse or mouse_speed (docs/INPUT_MAP.md). */
    if (same(key, key_length, "map")) {
        int bound = 0;
        for (size_t i = 0; i < PW_GAME_BUTTON_COUNT; i++) bound |= input->bindings[i].kind != PW_GAME_BIND_UNSET;
        if (!allow_map || input->map.on || bound || input->stick_keys_set ||
            (input->set & (SET_PRESET | SET_MOUSE | SET_SPEED | SET_KEYBOARD_STICK | SET_STICK_DEADZONE)) ||
            (input->map.seen & (1ull << MAP_SEEN_LOOSE)) || !same(v, n, "1"))
            return PW_ERR_MALFORMED;
        input->map.on = 1;
        input->map.seen |= 1ull << MAP_SEEN_ON;
        return PW_OK;
    }
    if (input->map.on) {
        if (is(key, key_length, "preset") || is(key, key_length, "mouse") || is(key, key_length, "mouse_speed"))
            return PW_ERR_MALFORMED;
        if (!shared) return map_field(&input->map, key, key_length, v, n);
    }
    if (is(key, key_length, "preset")) {
        if (!allow_preset || (input->set & SET_PRESET)) return PW_ERR_MALFORMED;
        if (preset_name(input->preset, sizeof(input->preset), v, n) != PW_OK) return PW_ERR_MALFORMED;
        input->set |= SET_PRESET;
        return PW_OK;
    }
    if (is(key, key_length, "player2")) {
        if (!allow_preset || (input->set & SET_PLAYER2)) return PW_ERR_MALFORMED;
        if (preset_name(input->player2, sizeof(input->player2), v, n) != PW_OK) return PW_ERR_MALFORMED;
        input->set |= SET_PLAYER2;
        return PW_OK;
    }
    if (is(key, key_length, "mode")) {
        if (input->set & SET_MODE) return PW_ERR_MALFORMED;
        if (is(v, n, "keyboard")) input->mode = PW_GAME_INPUT_KEYBOARD;
        else if (is(v, n, "xinput")) input->mode = PW_GAME_INPUT_XINPUT;
        else if (is(v, n, "playstation")) input->mode = PW_GAME_INPUT_PLAYSTATION;
        else return PW_ERR_UNSUPPORTED;
        input->set |= SET_MODE;
        return PW_OK;
    }
    if (is(key, key_length, "mouse")) {
        if (input->set & SET_MOUSE) return PW_ERR_MALFORMED;
        if (is(v, n, "none")) input->mouse = PW_GAME_STICK_NONE;
        else if (is(v, n, "left_stick")) input->mouse = PW_GAME_STICK_LEFT;
        else if (is(v, n, "right_stick")) input->mouse = PW_GAME_STICK_RIGHT;
        else return PW_ERR_UNSUPPORTED;
        input->set |= SET_MOUSE;
        return PW_OK;
    }
    if (is(key, key_length, "keyboard_stick")) {
        if (input->set & SET_KEYBOARD_STICK) return PW_ERR_MALFORMED;
        if (is(v, n, "none")) input->keyboard_stick = PW_GAME_STICK_NONE;
        else if (is(v, n, "left_stick")) input->keyboard_stick = PW_GAME_STICK_LEFT;
        else if (is(v, n, "right_stick")) input->keyboard_stick = PW_GAME_STICK_RIGHT;
        else return PW_ERR_UNSUPPORTED;
        input->set |= SET_KEYBOARD_STICK;
        return PW_OK;
    }
    if (is(key, key_length, "stick_deadzone")) {
        uint32_t deadzone;
        if ((input->set & SET_STICK_DEADZONE) || number(v, n, &deadzone) != PW_OK ||
            deadzone < 5 || deadzone > 70)
            return PW_ERR_MALFORMED;
        input->stick_deadzone = (uint8_t)deadzone;
        input->set |= SET_STICK_DEADZONE;
        return PW_OK;
    }
    for (size_t i = 0; i < sizeof(stick_key_names) / sizeof(stick_key_names[0]); i++) {
        PwGameBinding parsed = { 0, 0, 0 };
        int status;
        if (!is(key, key_length, stick_key_names[i].name)) continue;
        if (input->stick_keys_set & stick_key_names[i].bit) return PW_ERR_MALFORMED;
        if ((status = binding(v, n, &parsed)) != PW_OK) return status;
        if (parsed.kind != PW_GAME_BIND_KEY) return PW_ERR_UNSUPPORTED;
        input->stick_keys[stick_key_names[i].index] = parsed.code;
        input->stick_keys_set |= stick_key_names[i].bit;
        return PW_OK;
    }
    if (is(key, key_length, "mouse_speed")) {
        uint32_t speed;
        if ((input->set & SET_SPEED) || number(v, n, &speed) != PW_OK || !speed ||
            speed > PW_GAME_MOUSE_SPEED_MAX)
            return PW_ERR_MALFORMED;
        input->mouse_speed = speed;
        input->set |= SET_SPEED;
        return PW_OK;
    }
    if (is(key, key_length, "rumble")) {
        uint32_t rumble;
        if ((input->set & SET_RUMBLE) || number(v, n, &rumble) != PW_OK || rumble > PW_GAME_RUMBLE_MAX)
            return PW_ERR_MALFORMED;
        input->rumble = rumble;
        input->set |= SET_RUMBLE;
        return PW_OK;
    }
    for (size_t i = 0; i < PW_GAME_BUTTON_COUNT; i++) {
        if (!is(key, key_length, buttons[i].name)) continue;
        PwGameBinding parsed = { buttons[i].mask, 0, 0 };
        if (input->bindings[i].kind != PW_GAME_BIND_UNSET) return PW_ERR_MALFORMED;
        int status = binding(v, n, &parsed);
        if (status == PW_OK) input->bindings[i] = parsed;
        return status;
    }
    return PW_ERR_UNSUPPORTED;
}

static int display_field(PwGameDisplay *display, uint32_t *seen, const uint8_t *key,
                         size_t key_length, const uint8_t *v, size_t n)
{
    if (is(key, key_length, "desktop")) {
        const uint8_t *x = memchr(v, 'x', n);
        uint32_t w, h;
        if ((*seen & 1u) || !x || number(v, (size_t)(x - v), &w) != PW_OK ||
            number(x + 1, n - (size_t)(x - v) - 1, &h) != PW_OK ||
            w < PW_GAME_DESKTOP_MIN_W || h < PW_GAME_DESKTOP_MIN_H ||
            w > PW_GAME_DESKTOP_MAX_W || h > PW_GAME_DESKTOP_MAX_H)
            return PW_ERR_MALFORMED;
        display->width = w;
        display->height = h;
        *seen |= 1u;
        return PW_OK;
    }
    if (is(key, key_length, "view")) {
        if (*seen & 4u) return PW_ERR_MALFORMED;
        if (is(v, n, "window")) display->view = PW_GAME_VIEW_WINDOW;
        else if (is(v, n, "desktop")) display->view = PW_GAME_VIEW_DESKTOP;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 4u;
        return PW_OK;
    }
    if (is(key, key_length, "scaling")) {
        if (*seen & 2u) return PW_ERR_MALFORMED;
        if (is(v, n, "fit")) display->scaling = PW_GAME_SCALING_FIT;
        else if (is(v, n, "integer")) display->scaling = PW_GAME_SCALING_INTEGER;
        else if (is(v, n, "stretch")) display->scaling = PW_GAME_SCALING_STRETCH;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 2u;
        return PW_OK;
    }
    if (is(key, key_length, "show_fps")) {
        if (*seen & 8u) return PW_ERR_MALFORMED;
        if (is(v, n, "true")) display->show_fps = 1;
        else if (is(v, n, "false")) display->show_fps = 0;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 8u;
        return PW_OK;
    }
    if (is(key, key_length, "fps_counter")) {
        if (*seen & 512u) return PW_ERR_MALFORMED;
        if (is(v, n, "true")) display->fps_counter = 1;
        else if (is(v, n, "false")) display->fps_counter = 0;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 512u;
        return PW_OK;
    }
    if (is(key, key_length, "hud")) {
        if (*seen & 1024u) return PW_ERR_MALFORMED;
        if (is(v, n, "off")) display->hud = PW_GAME_HUD_OFF;
        else if (is(v, n, "fps")) display->hud = PW_GAME_HUD_FPS;
        else if (is(v, n, "frametimes")) display->hud = PW_GAME_HUD_FRAMETIMES;
        else if (is(v, n, "full")) display->hud = PW_GAME_HUD_FULL;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 1024u;
        return PW_OK;
    }
    if (is(key, key_length, "framegen")) {
        if (*seen & 128u) return PW_ERR_MALFORMED;
        if (is(v, n, "off")) display->framegen = 0;
        else if (is(v, n, "2")) display->framegen = 2;
        else if (is(v, n, "3")) display->framegen = 3;
        else if (is(v, n, "4")) display->framegen = 4;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 128u;
        return PW_OK;
    }
    if (is(key, key_length, "refresh")) {
        if (*seen & 16u) return PW_ERR_MALFORMED;
        if (is(v, n, "60")) display->refresh = 60;
        else if (is(v, n, "120")) display->refresh = 120;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 16u;
        return PW_OK;
    }
    if (is(key, key_length, "menu")) {
        if (*seen & 64u) return PW_ERR_MALFORMED;
        if (is(v, n, "true")) display->menu = 1;
        else if (is(v, n, "false")) display->menu = 0;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 64u;
        return PW_OK;
    }
    if (is(key, key_length, "frame_rate")) {
        if (*seen & 256u) return PW_ERR_MALFORMED;
        if (is(v, n, "0")) display->frame_rate = 0;
        else if (is(v, n, "120")) display->frame_rate = 120;
        else if (is(v, n, "60")) display->frame_rate = 60;
        else if (is(v, n, "40")) display->frame_rate = 40;
        else if (is(v, n, "30")) display->frame_rate = 30;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 256u;
        return PW_OK;
    }
    if (is(key, key_length, "opengl_thread")) {
        if (*seen & 32u) return PW_ERR_MALFORMED;
        if (is(v, n, "true")) display->opengl_thread = 1;
        else if (is(v, n, "false")) display->opengl_thread = 0;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 32u;
        return PW_OK;
    }
    return PW_ERR_UNSUPPORTED;
}

enum { SECTION_NONE, SECTION_APPLICATION, SECTION_DISPLAY, SECTION_INPUT, SECTION_DEBUG, SECTION_RUNTIME,
       SECTION_ENVIRONMENT, SECTION_LAUNCHER, SECTION_HELPER, SECTION_STEAM, SECTION_AUDIO };

/* [audio]: volume = 0..100 in at most three digits, microphone = on|off;
 * each once. */
static int audio_field(PwGameAudio *audio, uint32_t *seen, const uint8_t *key, size_t key_length,
                       const uint8_t *v, size_t n)
{
    if (is(key, key_length, "volume")) {
        uint32_t volume;
        if ((*seen & 1u) || n > 3 || number(v, n, &volume) != PW_OK || volume > PW_GAME_VOLUME_MAX)
            return PW_ERR_MALFORMED;
        audio->volume = volume;
        *seen |= 1u;
        return PW_OK;
    }
    if (is(key, key_length, "microphone")) {
        if (*seen & 2u) return PW_ERR_MALFORMED;
        if (is(v, n, "on")) audio->microphone = 1;
        else if (is(v, n, "off")) audio->microphone = 0;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 2u;
        return PW_OK;
    }
    return PW_ERR_UNSUPPORTED;
}

/* One line: its trimmed extent and where the next begins. */
static size_t next_line(const uint8_t *bytes, size_t length, size_t cursor,
                        const uint8_t **begin, const uint8_t **end)
{
    size_t start = cursor;

    while (cursor < length && bytes[cursor] != '\n' && bytes[cursor] != '\r') cursor++;
    *begin = bytes + start;
    *end = bytes + cursor;
    trim(begin, end);
    while (cursor < length && (bytes[cursor] == '\n' || bytes[cursor] == '\r')) cursor++;
    return cursor;
}

static int section_of(const uint8_t *begin, const uint8_t *end)
{
    if (end - begin < 3 || end[-1] != ']') return -1;
    begin++, end--;
    return is(begin, (size_t)(end - begin), "application") ? SECTION_APPLICATION :
           is(begin, (size_t)(end - begin), "display") ? SECTION_DISPLAY :
           is(begin, (size_t)(end - begin), "input") ? SECTION_INPUT :
           is(begin, (size_t)(end - begin), "launcher") ? SECTION_LAUNCHER :
           is(begin, (size_t)(end - begin), "helper") ? SECTION_HELPER :
           is(begin, (size_t)(end - begin), "steam") ? SECTION_STEAM :
           is(begin, (size_t)(end - begin), "audio") ? SECTION_AUDIO :
           is(begin, (size_t)(end - begin), "debug") ? SECTION_DEBUG :
           is(begin, (size_t)(end - begin), "runtime") ? SECTION_RUNTIME :
           is(begin, (size_t)(end - begin), "environment") ? SECTION_ENVIRONMENT : -1;
}

/* [launcher]: label and game_label, chain = off, chain_hops, after = N, or a line as in [input]. */
static int launcher_field(PwGameProfile *profile, const uint8_t *key, size_t key_length,
                          const uint8_t *v, size_t n)
{
    char *label = is(key, key_length, "label") ? profile->launcher_label :
                  is(key, key_length, "game_label") ? profile->game_label : NULL;

    if (is(key, key_length, "chain")) {
        if (profile->launcher_chain_off || profile->launcher_chain_hops || !is(v, n, "off")) return PW_ERR_MALFORMED;
        profile->launcher_chain_off = 1;
        return PW_OK;
    }
    if (is(key, key_length, "after")) {
        if (profile->launcher_after || n != 1 || v[0] < '1' || v[0] > '0' + PW_GAME_LAUNCHER_AFTER_MAX)
            return PW_ERR_MALFORMED;
        profile->launcher_after = (unsigned)(v[0] - '0');
        return PW_OK;
    }
    if (is(key, key_length, "chain_hops")) {
        /* One digit, 1 to the chain's own limit; once, and not with chain = off. */
        if (profile->launcher_chain_off || profile->launcher_chain_hops || n != 1 || v[0] < '1' ||
            v[0] > '0' + PW_GAME_CHAIN_HOPS_MAX)
            return PW_ERR_MALFORMED;
        profile->launcher_chain_hops = (unsigned)(v[0] - '0');
        return PW_OK;
    }
    if (!label) return input_field(&profile->launcher_input, key, key_length, v, n, 0, 1);
    if (label[0] || !n || n >= PW_GAME_LABEL_CAPACITY) return PW_ERR_MALFORMED;
    for (size_t i = 0; i < n; i++)
        if (!((v[i] >= 'a' && v[i] <= 'z') || (v[i] >= 'A' && v[i] <= 'Z') || (v[i] >= '0' && v[i] <= '9') ||
              v[i] == ' ' || v[i] == '-'))
            return PW_ERR_MALFORMED;
    memcpy(label, v, n);
    label[n] = 0;
    return PW_OK;
}

/* [helper]: program (a Windows path with a drive), ready (a relative path
 * below drive_c, '/' separated, without . or .. parts) and wait (seconds). */
static int helper_field(PwGameProfile *profile, const uint8_t *key, size_t key_length,
                        const uint8_t *v, size_t n)
{
    if (is(key, key_length, "identity")) {
        if (profile->helper_identity_launcher || !is(v, n, "launcher")) return PW_ERR_MALFORMED;
        profile->helper_identity_launcher = 1;
        return PW_OK;
    }
    if (is(key, key_length, "wait")) {
        uint32_t seconds = 0;
        if (profile->helper_wait || !n || n > 3) return PW_ERR_MALFORMED;
        for (size_t i = 0; i < n; i++) {
            if (v[i] < '0' || v[i] > '9') return PW_ERR_MALFORMED;
            seconds = seconds * 10 + (uint32_t)(v[i] - '0');
        }
        if (!seconds || seconds > PW_GAME_HELPER_WAIT_MAX) return PW_ERR_MALFORMED;
        profile->helper_wait = seconds;
        return PW_OK;
    }
    if (is(key, key_length, "program")) {
        if (profile->helper_program[0] || n < 4 || n >= PW_GAME_HELPER_PATH_CAPACITY) return PW_ERR_MALFORMED;
        if (!((v[0] >= 'A' && v[0] <= 'Z') || (v[0] >= 'a' && v[0] <= 'z')) || v[1] != ':' || v[2] != '\\')
            return PW_ERR_MALFORMED;
        for (size_t i = 0; i < n; i++)
            if (v[i] < 0x20 || v[i] == 0x7f || v[i] == '"' || v[i] == '/') return PW_ERR_MALFORMED;
        memcpy(profile->helper_program, v, n);
        profile->helper_program[n] = 0;
        return PW_OK;
    }
    if (is(key, key_length, "ready")) {
        size_t part = 0;
        if (profile->helper_ready[0] || !n || n >= PW_GAME_HELPER_PATH_CAPACITY) return PW_ERR_MALFORMED;
        for (size_t i = 0; i <= n; i++) {
            if (i < n && v[i] != '/') {
                if (!((v[i] >= 'a' && v[i] <= 'z') || (v[i] >= 'A' && v[i] <= 'Z') || (v[i] >= '0' && v[i] <= '9') ||
                      v[i] == '.' || v[i] == '-' || v[i] == '_'))
                    return PW_ERR_MALFORMED;
                continue;
            }
            /* a part ends: not empty, and not "." or ".." */
            if (i == part || (i - part <= 2 && v[part] == '.' && v[i - 1] == '.')) return PW_ERR_MALFORMED;
            part = i + 1;
        }
        memcpy(profile->helper_ready, v, n);
        profile->helper_ready[n] = 0;
        return PW_OK;
    }
    return PW_ERR_MALFORMED;
}

/* [steam]: install_dir, the game's folder in steamapps\common (one path part). */
static int steam_field(PwGameProfile *profile, const uint8_t *key, size_t key_length,
                       const uint8_t *v, size_t n)
{
    if (!is(key, key_length, "install_dir") || profile->steam_install_dir[0] ||
        !pw_steam_install_dir_valid((const char *)v, n))
        return PW_ERR_MALFORMED;
    memcpy(profile->steam_install_dir, v, n);
    profile->steam_install_dir[n] = 0;
    return PW_OK;
}

/* [debug] winedebug = Wine's channel list (e.g. +seh,warn+module,-all):
 * letters, digits and _ + - , = . only, so nothing but a WINEDEBUG value
 * reaches Wine's environment. */
static int env_value_char(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '+' || c == '-' || c == ',' || c == '.' || c == '=' || c == ':' || c == '/';
}

static int starts(const uint8_t *text, size_t length, const char *prefix)
{
    size_t n = strlen(prefix);
    return length >= n && !memcmp(text, prefix, n);
}

static int same(const uint8_t *text, size_t length, const char *name)
{
    return strlen(name) == length && !memcmp(text, name, length);
}

/* [debug] env = NAME=VALUE (src/pw_game_profile.h): only the families of
 * variables a game's graphics and the native CPU read, never one the title
 * sets itself, so a profile adds diagnostics but cannot change what the
 * title decides. DXVK_HUD/GALLIUM_HUD are checked against show_fps after
 * the whole profile is read. */
static int debug_env_field(PwGameProfile *profile, const uint8_t *value, size_t value_length)
{
    static const char *const families[] = { "PW_", "DXVK_", "VKD3D_", "MESA_", "GALLIUM_", "ZINK_", "RADV_",
                                            "VK_" };
    static const char *const title_set[] = { "PW_VK_BATCH", "PW_INPUT_SHARED_FAST", "GALLIUM_DRIVER" };
    const uint8_t *equals = memchr(value, '=', value_length);
    size_t name_length, data_length;
    PwGameDebugEnv *entry;
    int family = 0;

    if (!equals || profile->debug_env_count >= PW_GAME_DEBUG_ENV_MAX) return PW_ERR_MALFORMED;
    name_length = (size_t)(equals - value);
    data_length = value_length - name_length - 1;
    if (!name_length || name_length >= PW_GAME_DEBUG_ENV_NAME ||
        !data_length || data_length >= PW_GAME_DEBUG_ENV_VALUE)
        return PW_ERR_MALFORMED;
    for (size_t i = 0; i < name_length; i++) {
        uint8_t c = value[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return PW_ERR_MALFORMED;
    }
    for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++)
        family |= starts(value, name_length, families[i]);
    if (!family || starts(value, name_length, "PW_QPC_TSC_")) return PW_ERR_UNSUPPORTED;
    for (size_t i = 0; i < sizeof(title_set) / sizeof(title_set[0]); i++)
        if (same(value, name_length, title_set[i])) return PW_ERR_UNSUPPORTED;
    for (size_t i = 0; i < data_length; i++)
        if (!env_value_char(equals[1 + i])) return PW_ERR_MALFORMED;
    for (size_t i = 0; i < profile->debug_env_count; i++)
        if (same(value, name_length, profile->debug_env[i].name)) return PW_ERR_MALFORMED;
    entry = &profile->debug_env[profile->debug_env_count++];
    memcpy(entry->name, value, name_length);
    entry->name[name_length] = 0;
    memcpy(entry->value, equals + 1, data_length);
    entry->value[data_length] = 0;
    return PW_OK;
}

/* [environment] NAME = value (src/pw_game_profile.h): the same rules as
 * Playden's IsProsperoEnvironmentEntry, so a profile it writes is never
 * refused here. Names are upper-case identifiers of the graphics, input and
 * CPU-topology families, plus PW_MEDIA_DISABLE, PW_NSIPROXY_DISABLE and
 * WINE_LARGE_ADDRESS_AWARE as exactly 0 or 1 and the open-file budgets WINE_PS5_PARK_FILES and
 * WINE_PS5_CACHED_FILES as up to four digits; anything
 * that steers Wine, the loader or the prefix
 * (WINE*, LD_*, PATH, HOME) stays out, and so do the variables the title
 * derives from [display] and [input]. Values are printable ASCII without
 * quotes. Case matters, as in the environment itself. */
static int environment_field(PwGameProfile *profile, const uint8_t *key, size_t key_length,
                             const uint8_t *value, size_t value_length)
{
    static const char *const families[] = { "DXVK_", "MESA_", "RADV_", "SDL_" };
    PwGameEnvironmentEntry *entry;
    int media_disable = same(key, key_length, "PW_MEDIA_DISABLE") || same(key, key_length, "PW_NSIPROXY_DISABLE");
    int large_address = same(key, key_length, "WINE_LARGE_ADDRESS_AWARE");
    int file_count = same(key, key_length, "WINE_PS5_PARK_FILES") || same(key, key_length, "WINE_PS5_CACHED_FILES");
    int allowed = same(key, key_length, "WINE_CPU_TOPOLOGY") || media_disable || large_address || file_count;

    if (profile->environment_count >= PW_GAME_ENVIRONMENT_MAX || key_length >= PW_GAME_ENVIRONMENT_NAME ||
        !value_length || value_length >= PW_GAME_ENVIRONMENT_VALUE)
        return PW_ERR_MALFORMED;
    for (size_t i = 0; i < key_length; i++) {
        uint8_t c = key[i];
        if (!((c >= 'A' && c <= 'Z') || c == '_' || (i && c >= '0' && c <= '9'))) return PW_ERR_MALFORMED;
    }
    /* a family name alone (DXVK_) is not a variable */
    for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++)
        allowed |= starts(key, key_length, families[i]) && key_length > strlen(families[i]);
    if (!allowed || same(key, key_length, "DXVK_HUD") || same(key, key_length, "SDL_JOYSTICK_RAWINPUT"))
        return PW_ERR_UNSUPPORTED;
    if ((media_disable || large_address) && (value_length != 1 || (value[0] != '0' && value[0] != '1')))
        return PW_ERR_MALFORMED;
    for (size_t i = 0; file_count && i < value_length; i++)
        if (value[i] < '0' || value[i] > '9' || value_length > 4) return PW_ERR_MALFORMED;
    for (size_t i = 0; i < value_length; i++)
        if (value[i] < 0x20 || value[i] > 0x7e || value[i] == '"' || value[i] == '\'') return PW_ERR_MALFORMED;
    for (size_t i = 0; i < profile->environment_count; i++)
        if (same(key, key_length, profile->environment[i].name)) return PW_ERR_MALFORMED;
    entry = &profile->environment[profile->environment_count++];
    memcpy(entry->name, key, key_length);
    entry->name[key_length] = 0;
    memcpy(entry->value, value, value_length);
    entry->value[value_length] = 0;
    return PW_OK;
}

static int debug_field(PwGameProfile *profile, const uint8_t *key, size_t key_length,
                       const uint8_t *value, size_t value_length)
{
    if (is(key, key_length, "env")) return debug_env_field(profile, value, value_length);
    if (!is(key, key_length, "winedebug")) return PW_ERR_MALFORMED;
    if (!value_length || value_length >= sizeof(profile->winedebug) || profile->winedebug[0])
        return PW_ERR_MALFORMED;
    for (size_t i = 0; i < value_length; i++) {
        uint8_t c = value[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '+' || c == '-' || c == ',' || c == '=' || c == '.'))
            return PW_ERR_MALFORMED;
    }
    memcpy(profile->winedebug, value, value_length);
    profile->winedebug[value_length] = 0;
    return PW_OK;
}

/* [runtime] thread_scheduling, shared_input, fast_clock: true/false or
 * 1/0; cpu: native or translator; version: 1 or 2; each once. A version
 * this title does not know is refused, so a profile written for newer
 * defaults never runs with older ones. */
/* [runtime] system_locale and user_locale: Windows locale names and the
 * Unix locale Wine reads for them. The console's C library has no locales,
 * so Wine takes the name from the environment (patch 1028). Names are in
 * lower case, as is() compares them. */
static const struct { const char *windows, *unix_name; } runtime_locales[] = {
    { "en-us", "en_US.UTF-8" }, { "en-gb", "en_GB.UTF-8" }, { "de-de", "de_DE.UTF-8" },
    { "fr-fr", "fr_FR.UTF-8" }, { "es-es", "es_ES.UTF-8" }, { "it-it", "it_IT.UTF-8" },
    { "pt-br", "pt_BR.UTF-8" }, { "pl-pl", "pl_PL.UTF-8" }, { "ru-ru", "ru_RU.UTF-8" },
    { "ja-jp", "ja_JP.UTF-8" }, { "ko-kr", "ko_KR.UTF-8" }, { "zh-cn", "zh_CN.UTF-8" },
    { "zh-tw", "zh_TW.UTF-8" },
};

static int runtime_field(PwGameRuntime *runtime, uint32_t *seen, const uint8_t *key, size_t key_length,
                         const uint8_t *v, size_t n)
{
    uint32_t bit;
    int *field, on;
    const char **locale = NULL;

    if (is(key, key_length, "system_locale")) bit = 32u, locale = &runtime->system_locale;
    else if (is(key, key_length, "user_locale")) bit = 64u, locale = &runtime->user_locale;
    if (locale) {
        if (*seen & bit) return PW_ERR_MALFORMED;
        for (size_t i = 0; i < sizeof(runtime_locales) / sizeof(runtime_locales[0]); i++)
            if (is(v, n, runtime_locales[i].windows)) {
                *locale = runtime_locales[i].unix_name;
                *seen |= bit;
                return PW_OK;
            }
        return PW_ERR_UNSUPPORTED;
    }

    if (is(key, key_length, "cpu")) {
        if (*seen & 2u) return PW_ERR_MALFORMED;
        if (is(v, n, "native")) runtime->cpu = PW_GAME_CPU_NATIVE;
        else if (is(v, n, "translator")) runtime->cpu = PW_GAME_CPU_TRANSLATOR;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 2u;
        return PW_OK;
    }
    if (is(key, key_length, "version")) {
        if (*seen & 16u) return PW_ERR_MALFORMED;
        if (is(v, n, "1")) runtime->version = 1;
        else if (is(v, n, "2")) runtime->version = 2;
        else return PW_ERR_UNSUPPORTED;
        *seen |= 16u;
        return PW_OK;
    }
    if (is(key, key_length, "thread_scheduling")) bit = 1u, field = &runtime->thread_scheduling;
    else if (is(key, key_length, "shared_input")) bit = 4u, field = &runtime->shared_input;
    else if (is(key, key_length, "fast_clock")) bit = 8u, field = &runtime->fast_clock;
    else return PW_ERR_UNSUPPORTED;
    if (*seen & bit) return PW_ERR_MALFORMED;
    if (is(v, n, "true") || is(v, n, "1")) on = 1;
    else if (is(v, n, "false") || is(v, n, "0")) on = 0;
    else return PW_ERR_UNSUPPORTED;
    *field = on;
    *seen |= bit;
    return PW_OK;
}

/* key = value lines of the display/input sections; application lines are
 * left to pw_app_profile. */
static int parse_sections(const uint8_t *bytes, size_t length, PwGameProfile *profile,
                          PwGameInput *input_only, size_t *application_end)
{
    int section = SECTION_NONE;
    uint32_t seen_sections = 0, display_seen = 0, runtime_seen = 0, audio_seen = 0;
    size_t cursor = 0;

    while (cursor < length) {
        const uint8_t *begin, *end, *equals, *key_end, *value;
        size_t line = cursor;

        cursor = next_line(bytes, length, cursor, &begin, &end);
        if (begin == end || *begin == ';' || *begin == '#') continue;
        if (*begin == '[') {
            int next = section_of(begin, end);
            if (next < 0 || (seen_sections & (1u << next))) return PW_ERR_MALFORMED;
            if (input_only ? next != SECTION_INPUT :
                (section == SECTION_NONE) != (next == SECTION_APPLICATION))
                return PW_ERR_MALFORMED;
            if (section == SECTION_APPLICATION && application_end) *application_end = line;
            seen_sections |= 1u << next;
            if (next == SECTION_LAUNCHER && profile) profile->has_launcher = 1;
            if (next == SECTION_HELPER && profile) profile->has_helper = 1;
            section = next;
            continue;
        }
        if (section == SECTION_NONE) return PW_ERR_MALFORMED;
        if (section == SECTION_APPLICATION) continue;
        for (equals = begin; equals < end && *equals != '='; equals++) {}
        if (equals == end) return PW_ERR_MALFORMED;
        key_end = equals;
        trim(&begin, &key_end);
        value = equals + 1;
        trim(&value, &end);
        if (begin == key_end) return PW_ERR_MALFORMED;
        int status = section == SECTION_LAUNCHER ?
            launcher_field(profile, begin, (size_t)(key_end - begin), value, (size_t)(end - value)) :
            section == SECTION_HELPER ?
            helper_field(profile, begin, (size_t)(key_end - begin), value, (size_t)(end - value)) :
            section == SECTION_STEAM ?
            steam_field(profile, begin, (size_t)(key_end - begin), value, (size_t)(end - value)) :
            section == SECTION_AUDIO ?
            audio_field(&profile->audio, &audio_seen, begin, (size_t)(key_end - begin), value, (size_t)(end - value)) :
            section == SECTION_ENVIRONMENT ?
            environment_field(profile, begin, (size_t)(key_end - begin), value, (size_t)(end - value)) :
            section == SECTION_DEBUG ?
            debug_field(profile, begin, (size_t)(key_end - begin), value, (size_t)(end - value)) :
            section == SECTION_RUNTIME ?
            runtime_field(&profile->runtime, &runtime_seen, begin, (size_t)(key_end - begin),
                          value, (size_t)(end - value)) :
            section == SECTION_DISPLAY ?
            display_field(&profile->display, &display_seen, begin, (size_t)(key_end - begin),
                          value, (size_t)(end - value)) :
            input_field(input_only ? input_only : &profile->input, begin,
                        (size_t)(key_end - begin), value, (size_t)(end - value), !input_only, !input_only);
        if (status != PW_OK) return status;
    }
    if (input_only ? !(seen_sections & (1u << SECTION_INPUT)) :
        !(seen_sections & (1u << SECTION_APPLICATION)))
        return PW_ERR_MALFORMED;
    /* [launcher] after = N needs the chain. */
    if (profile && profile->launcher_after && profile->launcher_chain_off) return PW_ERR_MALFORMED;
    /* [helper] names its program. */
    if (profile && profile->has_helper && !profile->helper_program[0]) return PW_ERR_MALFORMED;
    /* [steam] names the folder. */
    if (profile && (seen_sections & (1u << SECTION_STEAM)) && !profile->steam_install_dir[0]) return PW_ERR_MALFORMED;
    return PW_OK;
}

size_t pw_game_runtime_env(const PwGameRuntime *runtime, PwGameEnv *env)
{
    size_t count = 0;

    if (!runtime || !env) return 0;
    if (runtime->thread_scheduling) env[count++] = (PwGameEnv){ "WINE_PS5_SCHED", "1" };
    if (runtime->shared_input) env[count++] = (PwGameEnv){ "PW_INPUT_SHARED_FAST", "1" };
    if (runtime->system_locale) env[count++] = (PwGameEnv){ "LC_CTYPE", runtime->system_locale };
    if (runtime->user_locale) env[count++] = (PwGameEnv){ "LC_MESSAGES", runtime->user_locale };
    return count;
}

int pw_game_launcher_input_at(const PwGameProfile *profile, unsigned depth)
{
    return profile && profile->has_launcher && !profile->launcher_chain_off && depth == profile->launcher_after;
}

int pw_game_launcher_chains(const PwGameProfile *profile, unsigned depth)
{
    const unsigned hops = profile->launcher_chain_hops ? profile->launcher_chain_hops : PW_GAME_CHAIN_HOPS_MAX;

    return profile->has_launcher && !profile->launcher_chain_off && depth < hops;
}

int pw_game_profile_version(const PwGameProfile *profile)
{
    return profile && profile->runtime.version == 2 ? 2 : 1;
}

/* Whether a RADV_PERFTEST value turns on pswave32: options are split at
 * commas and spaces, as Mesa's parse_debug_string splits them. */
static int perftest_has_pswave32(const char *value)
{
    while (*value) {
        size_t length;

        while (*value == ',' || *value == ' ') value++;
        for (length = 0; value[length] && value[length] != ',' && value[length] != ' '; length++) {}
        if (is((const uint8_t *)value, length, "pswave32")) return 1;
        value += length;
    }
    return 0;
}

size_t pw_game_version_env(const PwGameProfile *profile, PwGameEnv *env)
{
    int wave32 = 0;

    if (!profile || !env || pw_game_profile_version(profile) != 1) return 0;
    for (size_t i = 0; i < profile->environment_count + profile->debug_env_count; i++) {
        const char *name = i < profile->environment_count ? profile->environment[i].name :
            profile->debug_env[i - profile->environment_count].name;
        const char *value = i < profile->environment_count ? profile->environment[i].value :
            profile->debug_env[i - profile->environment_count].value;

        if (!strcmp(name, "RADV_PS5_PS_WAVE64")) return 0;
        if (!strcmp(name, "RADV_PERFTEST") && perftest_has_pswave32(value)) wave32 = 1;
    }
    if (wave32) return 0;
    env[0] = (PwGameEnv){ "RADV_PS5_PS_WAVE64", "1" };
    return 1;
}

size_t pw_game_display_env(const PwGameDisplay *display, PwGameEnv *env)
{
    if (!display || !env) return 0;
    /* Always both: a title declares the 120 Hz output, so a game with no
     * refresh line must still ask for 60. */
    env[0] = (PwGameEnv){ "PS5_VIDEOOUT_REFRESH", display->refresh == 120 ? "120" : "60" };
    switch (display->frame_rate) {
    case 120: env[1] = (PwGameEnv){ "PS5_VIDEOOUT_FRAME_RATE", "120" }; break;
    case 60: env[1] = (PwGameEnv){ "PS5_VIDEOOUT_FRAME_RATE", "60" }; break;
    case 40: env[1] = (PwGameEnv){ "PS5_VIDEOOUT_FRAME_RATE", "40" }; break;
    case 30: env[1] = (PwGameEnv){ "PS5_VIDEOOUT_FRAME_RATE", "30" }; break;
    default: env[1] = (PwGameEnv){ "PS5_VIDEOOUT_FRAME_RATE", "0" }; break;
    }
    return 2;
}

size_t pw_game_debug_env(const PwGameProfile *profile, PwGameEnv *env)
{
    if (!profile || !env) return 0;
    for (size_t i = 0; i < profile->debug_env_count; i++)
        env[i] = (PwGameEnv){ profile->debug_env[i].name, profile->debug_env[i].value };
    return profile->debug_env_count;
}

size_t pw_game_environment_env(const PwGameProfile *profile, PwGameEnv *env)
{
    if (!profile || !env) return 0;
    for (size_t i = 0; i < profile->environment_count; i++)
        env[i] = (PwGameEnv){ profile->environment[i].name, profile->environment[i].value };
    return profile->environment_count;
}

int pw_game_nsiproxy_disabled(const PwGameProfile *profile)
{
    if (!profile) return 0;
    for (size_t i = 0; i < profile->environment_count; i++)
        if (!strcmp(profile->environment[i].name, "PW_NSIPROXY_DISABLE")) return !strcmp(profile->environment[i].value, "1");
    return 0;
}

const char *pw_game_ntoskrnl_hosted(const PwGameProfile *profile, int pad_mode)
{
    const int disabled = pw_game_nsiproxy_disabled(profile);

    /* The pad modes host the controller's drivers whatever the switch says;
     * "winebus" leaves nsiproxy out (Wine patch 1008). */
    if (pad_mode) return disabled ? "winebus" : "1";
    /* nsiproxy's Unix side has no WoW64 thunks: a 32-bit game hosts nothing. */
    if (disabled || !profile || profile->app.architecture == PW_APP_ARCH_PE32) return NULL;
    return "nsiproxy";
}

int pw_game_cpu_native(const PwGameProfile *profile)
{
    if (!profile || profile->app.architecture != PW_APP_ARCH_PE32) return 0;
    if (profile->runtime.cpu == PW_GAME_CPU_NATIVE) return 1;
    if (profile->runtime.cpu == PW_GAME_CPU_TRANSLATOR) return 0;
    return 1;
}

size_t pw_game_cpu_env(const PwGameProfile *profile, PwGameEnv *env)
{
    if (!env || !pw_game_cpu_native(profile)) return 0;
    /* patch 0611; the native CPU never runs without the batching */
    env[0] = (PwGameEnv){ "WINE_PS5_WOW64_CPU", "wow64native.dll" };
    env[1] = (PwGameEnv){ "PW_VK_BATCH", "1" };
    return 2;
}

size_t pw_game_graphics_env(const PwGameProfile *profile, PwGameEnv *env)
{
    size_t count = 0;
    int zink;
    if (!profile || !env) return 0;
    zink = profile->app.graphics == PW_APP_GRAPHICS_ZINK;
    if (zink) {
        int opted = 0;
        env[count++] = (PwGameEnv){ "GALLIUM_DRIVER", "zink" };
        /* Zink writes its descriptors into a mapped descriptor buffer and never
         * reads them back, so winevulkan may defer vkGetDescriptorEXT (99% of
         * its crossings in Counter-Strike 1.6). [debug] env = PW_VK_DEFER_DESCRIPTORS=0
         * opts out. */
        for (size_t i = 0; i < profile->debug_env_count; i++)
            opted |= !strcmp(profile->debug_env[i].name, "PW_VK_DEFER_DESCRIPTORS");
        if (!opted) env[count++] = (PwGameEnv){ "PW_VK_DEFER_DESCRIPTORS", "1" };
    }
    /* DXVK's HUD draws the frame rate and the title's menu (its "menu" item,
     * which an upstream DXVK ignores); Mesa's has no menu. With frame
     * generation the frame rate is the generator's own counter: the backend
     * counts only the game's frames, before the pictures between them. The
     * driver's overlay (hud) replaces both counters and the generator's, so
     * one overlay draws; DXVK's HUD still draws the menu. */
    int framegen = profile->display.framegen >= 2 && profile->display.framegen <= 4;
    int hud = profile->display.hud >= PW_GAME_HUD_FPS && profile->display.hud <= PW_GAME_HUD_FULL;
    int fps = profile->display.show_fps && !framegen && !hud;
    if (zink) {
        if (fps) env[count++] = (PwGameEnv){ "GALLIUM_HUD", "simple,fps" };
    } else if (fps || profile->display.menu) {
        env[count++] = (PwGameEnv){ "DXVK_HUD", !profile->display.menu ? "fps" : fps ? "fps,menu" : "menu" };
    }
    /* Frame generation lives in the Vulkan driver (wine/ps5/pw_framegen.cpp). */
    if (framegen) {
        static const char *const factors[] = { "2", "3", "4" };
        env[count++] = (PwGameEnv){ "PW_FRAMEGEN", factors[profile->display.framegen - 2] };
        if (profile->display.show_fps && !hud) env[count++] = (PwGameEnv){ "PW_FRAMEGEN_HUD", "1" };
    } else if (profile->display.fps_counter && !hud) {
        /* A backend with no counter of its own: the driver draws one. */
        env[count++] = (PwGameEnv){ "PW_FRAMEGEN_COUNTER", "1" };
    }
    /* The overlay, drawn by the driver (wine/ps5/pw_hud.h) for every backend that presents with Vulkan. */
    if (hud) {
        static const char *const levels[] = { "fps", "frametimes", "full" };
        env[count++] = (PwGameEnv){ "PW_HUD", levels[profile->display.hud - PW_GAME_HUD_FPS] };
    }
    return count;
}

void pw_game_input_init(PwGameInput *input)
{
    if (!input) return;
    memset(input, 0, sizeof(*input));
    input->mouse_speed = PW_GAME_MOUSE_SPEED_DEFAULT;
    input->rumble = PW_GAME_RUMBLE_MAX;
    input->stick_deadzone = 25;
    input->stick_keys[0] = 'W';
    input->stick_keys[1] = 'S';
    input->stick_keys[2] = 'A';
    input->stick_keys[3] = 'D';
    for (size_t i = 0; i < PW_GAME_BUTTON_COUNT; i++) input->bindings[i].mask = buttons[i].mask;
}

int pw_game_profile_parse(const uint8_t *bytes, size_t length, PwGameProfile *profile)
{
    PwGameProfile parsed;
    size_t application_end = length;
    int status;

    if (!bytes || !profile || !length) return PW_ERR_PRECONDITION;
    if (length > PW_APP_PROFILE_MAX_BYTES) return PW_ERR_LIMIT;
    memset(&parsed, 0, sizeof(parsed));
    pw_game_input_init(&parsed.input);
    parsed.input.mouse_speed = 0;       /* unset until a line sets it */
    pw_game_input_init(&parsed.launcher_input);
    parsed.display.show_fps = 1;        /* on unless the profile says false */
    parsed.display.refresh = 60;
    parsed.audio.volume = PW_GAME_VOLUME_MAX;
    parsed.audio.microphone = 1;
    if ((status = parse_sections(bytes, length, &parsed, NULL, &application_end)) != PW_OK)
        return status;
    if ((status = pw_app_profile_parse(bytes, application_end, &parsed.app)) != PW_OK)
        return status;
    if (parsed.input.map.on && (status = map_finish(&parsed.input.map)) != PW_OK) return status;
    if (parsed.launcher_input.map.on && (status = map_finish(&parsed.launcher_input.map)) != PW_OK) return status;
    /* show_fps and menu set the HUD variable themselves (pw_game_graphics_env). */
    for (size_t i = 0; (parsed.display.show_fps || parsed.display.menu) && i < parsed.debug_env_count; i++)
        if (!strcmp(parsed.debug_env[i].name, "DXVK_HUD") || !strcmp(parsed.debug_env[i].name, "GALLIUM_HUD"))
            return PW_ERR_UNSUPPORTED;
    /* and framegen, fps_counter and hud set the driver's PW_FRAMEGEN and PW_HUD variables. */
    int driver_env = parsed.display.framegen || parsed.display.fps_counter || parsed.display.hud;
    for (size_t i = 0; driver_env && i < parsed.debug_env_count; i++)
        if (!strncmp(parsed.debug_env[i].name, "PW_FRAMEGEN", 11) || !strcmp(parsed.debug_env[i].name, "PW_HUD"))
            return PW_ERR_UNSUPPORTED;
    for (size_t i = 0; driver_env && i < parsed.environment_count; i++)
        if (!strncmp(parsed.environment[i].name, "PW_FRAMEGEN", 11) || !strcmp(parsed.environment[i].name, "PW_HUD"))
            return PW_ERR_UNSUPPORTED;
    /* A variable is set by one section only: [debug] env or [environment]. */
    for (size_t i = 0; i < parsed.environment_count; i++)
        for (size_t j = 0; j < parsed.debug_env_count; j++)
            if (!strcmp(parsed.environment[i].name, parsed.debug_env[j].name)) return PW_ERR_MALFORMED;
    *profile = parsed;
    return PW_OK;
}

int pw_game_input_parse(const uint8_t *bytes, size_t length, PwGameInput *input)
{
    PwGameProfile unused;
    PwGameInput parsed;
    int status;

    if (!bytes || !input || !length) return PW_ERR_PRECONDITION;
    if (length > PW_APP_PROFILE_MAX_BYTES) return PW_ERR_LIMIT;
    memset(&unused, 0, sizeof(unused));
    pw_game_input_init(&parsed);
    parsed.mouse_speed = 0;
    if ((status = parse_sections(bytes, length, &unused, &parsed, NULL)) != PW_OK) return status;
    pw_game_input_overlay(input, &parsed);
    return PW_OK;
}

void pw_game_input_overlay(PwGameInput *base, const PwGameInput *overrides)
{
    if (!base || !overrides) return;
    if (overrides->set & SET_MODE) base->mode = overrides->mode;
    if (overrides->set & SET_MOUSE) base->mouse = overrides->mouse;
    if (overrides->set & SET_SPEED) base->mouse_speed = overrides->mouse_speed;
    if (overrides->set & SET_RUMBLE) base->rumble = overrides->rumble;
    if (overrides->set & SET_KEYBOARD_STICK) base->keyboard_stick = overrides->keyboard_stick;
    if (overrides->set & SET_STICK_DEADZONE) base->stick_deadzone = overrides->stick_deadzone;
    for (size_t i = 0; i < 4; i++)
        if (overrides->stick_keys_set & (1u << i)) base->stick_keys[i] = overrides->stick_keys[i];
    base->stick_keys_set |= overrides->stick_keys_set;
    base->set |= overrides->set & (SET_MODE | SET_MOUSE | SET_SPEED | SET_RUMBLE | SET_KEYBOARD_STICK |
                             SET_STICK_DEADZONE);
    for (size_t i = 0; i < PW_GAME_BUTTON_COUNT; i++)
        if (overrides->bindings[i].kind != PW_GAME_BIND_UNSET) base->bindings[i] = overrides->bindings[i];
    if (overrides->map.on) base->map = overrides->map;
}

void pw_game_input_default_mode(PwGameInput *input)
{
    if (!input || (input->set & SET_MODE) || input->mouse != PW_GAME_STICK_NONE) return;
    for (size_t i = 0; i < PW_GAME_BUTTON_COUNT; i++)
        if (input->bindings[i].kind != PW_GAME_BIND_UNSET) return;
    input->mode = PW_GAME_INPUT_XINPUT;
}

uint32_t pw_game_button_mask(size_t index)
{
    return index < PW_GAME_BUTTON_COUNT ? buttons[index].mask : 0u;
}
