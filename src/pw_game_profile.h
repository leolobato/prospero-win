/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_GAME_PROFILE_H
#define PW_GAME_PROFILE_H
/*
 * A game's profile for the Wine title: the [application] section read by
 * pw_app_profile, plus how the game is shown and played.
 *
 *   [display]
 *   desktop = 800x600      ; Wine's desktop size (default: the driver's)
 *   scaling = fit          ; fit (keep aspect, fill the screen), integer, stretch
 *   view = window          ; window: show the game's windows; desktop: all of it
 *   show_fps = true        ; a frame-rate counter in the top left (default: true):
 *                          ; DXVK's HUD, or Mesa's for graphics = opengl; with
 *                          ; framegen, frame generation's own instead, the
 *                          ; game's frames and the screen's pictures a second
 *                          ; ("30 -> 60", PW_FRAMEGEN_HUD), for any backend
 *   menu = true            ; L3+R3 opens prospero-win's menu over the game
 *                          ; (pw_game_menu; drawn by DXVK's HUD, so DXVK games
 *                          ; only); default false
 *   fps_counter = true     ; the Vulkan driver draws the frame rate, for a
 *                          ; backend with no counter of its own (off by
 *                          ; default; framegen's counter comes first)
 *   hud = frametimes       ; the Vulkan driver's performance overlay, for
 *                          ; every backend that presents with Vulkan (DXVK,
 *                          ; vkd3d-proton, Zink): off (default), fps, frametimes
 *                          ; (adds frame times, the lowest, average and highest
 *                          ; frame rate of 10 s and a graph) or full (adds the
 *                          ; game's size against the output's, CPU and memory).
 *                          ; It replaces show_fps's and fps_counter's counters
 *                          ; and framegen's, and shows framegen's "30>60"
 *                          ; (PW_HUD)
 *   framegen = 2           ; frame generation: the screen gets 2, 3 or 4
 *                          ; pictures for each frame the game draws, the ones
 *                          ; between made by MihawkGen in the Vulkan driver
 *                          ; (PW_FRAMEGEN); off by default. At the console's
 *                          ; 60 Hz, 2 takes a 30 fps game to 60
 *   refresh = 120          ; the video output's rate, 60 or 120 (default 60):
 *                          ; 120 needs a 120 Hz TV; a game that counts time
 *                          ; in frames runs too fast (PS5_VIDEOOUT_REFRESH)
 *   frame_rate = 60        ; the most frames a second the game shows: 0 (no
 *                          ; cap, the default), 120, 60, 40 or 30, paced by
 *                          ; the output (PS5_VIDEOOUT_FRAME_RATE)
 *   opengl_thread = true   ; accepted and ignored: it set the PS5 OpenGL
 *                          ; SDK's glthread, which Zink replaced
 *
 *   [input]
 *   preset = pinball       ; an input file shared between profiles
 *   mode = keyboard        ; keyboard (buttons send keys/mouse), xinput (also
 *                          ; the game's XInput controller) or playstation
 *                          ; (also the game's controller, as a DualShock 4
 *                          ; on its HID bus and no XInput controller);
 *                          ; default: xinput when nothing is bound,
 *                          ; keyboard otherwise
 *   mouse = right_stick    ; a stick moves the pointer: left_stick, right_stick, none
 *   mouse_speed = 1200     ; pointer pixels per second at full tilt
 *   rumble = 50            ; how strongly the DualSense vibrates for the
 *                          ; game, 0 (off) to 100 (the default)
 *   keyboard_stick = right_stick ; turn one stick into key presses: left_stick,
 *                                ; right_stick or none (default none)
 *   stick_deadzone = 25    ; activation threshold, percent (5..70)
 *   stick_up = w           ; keys for the four stick directions; defaults WASD
 *   stick_down = s
 *   stick_left = a
 *   stick_right = d
 *   cross = space          ; <button> = <key> | mouse_left | mouse_right |
 *   r2 = mouse_left        ;            mouse_middle | vk:0xNN | none
 *                          ; in xinput or playstation mode a button
 *                          ; bound to a key or a mouse button sends
 *                          ; only that, not the controller's button
 *   player2 = pinball-p2   ; a keyboard preset for a second DualSense, the pad
 *                          ; of another signed-in user (local multiplayer)
 *
 *   [launcher]             ; the game starts through a launcher (off without
 *                          ; this section): a program it starts runs next, in
 *                          ; a restart of the title (exec chain). The lines
 *   label = Mouse          ; are those of [input], without preset= or player2=,
 *   game_label = Gamepad   ; for the first program; those after it use [input].
 *   mouse = left_stick     ; Holding the touchpad swaps the two; label and
 *                          ; game_label name them in the notification
 *   chain = off            ; no exec chain: the game starts on [input], and
 *                          ; these lines are only what holding the touchpad
 *                          ; swaps to (for menus a controller can't use)
 *   chain_hops = 1         ; how many programs in a row the chain may record
 *                          ; (1-4, default 4): with 1 only the first program's
 *                          ; start runs next; a program it starts is refused,
 *                          ; as for a game without [launcher] (a crash
 *                          ; reporter the game starts doesn't restart the
 *                          ; title when the game ends). Not with chain = off
 *   after = 1              ; the launcher is not the first program but the one
 *                          ; the chain runs after N programs (1-3; capability
 *                          ; launcher-after): those before it, a starter that
 *                          ; only starts the launcher, use [input] as well
 *
 *   [helper]               ; a second program beside the game, in a local
 *                          ; process on the same Wine server (off without
 *   program = C:\Tools\service.exe  ; this section). program is required: a
 *   ready = tools/service.ready     ; Windows path. The game starts once the
 *   wait = 30              ; program has written ready, a file below drive_c,
 *                          ; or after wait seconds (1-120, default 30); with
 *                          ; no ready line it starts as soon as the program
 *                          ; does. The game runs without its helper when the
 *                          ; process cannot start
 *   identity = launcher    ; this helper is the game's required storefront
 *                          ; launcher: the runtime reports it as the game's
 *                          ; parent and answers module queries about it
 *
 *   [audio]
 *   volume = 50            ; how loud the game plays, 0 (muted) to 100 (the
 *                          ; default): a gain on the title's mix, so it
 *                          ; follows the output to a headset; 1-3 digits
 *   microphone = off       ; on (the default): Wine lists the console's
 *                          ; microphone as the game's capture device; off:
 *                          ; no capture device, and the title never opens
 *                          ; the microphone
 *
 *   [debug]
 *   winedebug = +seh,+virtual   ; Wine's debug channels for this game (default:
 *                               ; the title's, err+all,+loaddll,+process)
 *   env = PW_NATIVE_PROFILE=1   ; one more variable for Wine's environment,
 *                               ; up to 5 env lines: names start with PW_,
 *                               ; DXVK_, VKD3D_, MESA_, GALLIUM_, ZINK_, RADV_
 *                               ; or VK_,
 *                               ; and may not be one the title sets itself
 *                               ; (PW_VK_BATCH, PW_INPUT_SHARED_FAST,
 *                               ; PW_QPC_TSC_*, GALLIUM_DRIVER, DXVK_HUD
 *                               ; or GALLIUM_HUD while show_fps or menu is on,
 *                               ; and PW_FRAMEGEN* or PW_HUD while framegen,
 *                               ; fps_counter or hud is on);
 *                               ; values: letters, digits and _ + - , . = : /
 *
 *   [environment]
 *   WINE_CPU_TOPOLOGY = 4:0,1,2,3   ; more variables for this game's Wine
 *   DXVK_FRAME_RATE = 60            ; environment, at most 8: names start with
 *                                   ; DXVK_, MESA_, RADV_ or SDL_, or are
 *                                   ; WINE_CPU_TOPOLOGY, PW_MEDIA_DISABLE,
 *                                   ; PW_NSIPROXY_DISABLE (1: the game hosts
 *                                   ; no nsiproxy) or
 *                                   ; WINE_LARGE_ADDRESS_AWARE (exactly 0 or
 *                                   ; 1: 1 gives a 32-bit program 4 GB), or
 *                                   ; WINE_PS5_PARK_FILES or
 *                                   ; WINE_PS5_CACHED_FILES (up to four
 *                                   ; digits: the open-file budgets of patch
 *                                   ; 0993); case matters. Refused:
 *                                   ; names the title sets itself (DXVK_HUD,
 *                                   ; SDL_JOYSTICK_RAWINPUT) and names a [debug]
 *                                   ; env line sets. They come after the title's
 *                                   ; own, so MESA_SHADER_CACHE_DIR overrides it.
 *                                   ; Values: printable ASCII without quotes
 *
 *   [runtime]
 *   thread_scheduling = true    ; Windows threads take turns and get their
 *                               ; priorities (WINE_PS5_SCHED=1); true/false
 *                               ; or 1/0, default false
 *   cpu = native                ; a 32-bit game's CPU backend: native (runs
 *                               ; its code directly, with Vulkan batching) or
 *                               ; translator (wowprospero); default native,
 *                               ; translator for builtin OpenGL games; native
 *                               ; for explicit graphics=zink
 *   shared_input = true         ; GetKeyState answered from Wine's shared
 *                               ; input memory, without a crossing
 *                               ; (PW_INPUT_SHARED_FAST=1); default false
 *   fast_clock = true           ; QueryPerformanceCounter from the TSC
 *                               ; (patch 0900): the title measures the TSC
 *                               ; frequency at launch and sets
 *                               ; PW_QPC_TSC_VALIDATED/PW_QPC_TSC_HZ only
 *                               ; when it is consistent; default false
 *   system_locale = ja-JP       ; Windows' system locale, which sets the code
 *                               ; page of programs that are not Unicode
 *                               ; (LC_CTYPE=ja_JP.UTF-8; Wine patch 1028)
 *   user_locale = en-US         ; Windows' user locale, which Wine uses
 *                               ; for the UI language the game is told
 *                               ; (LC_MESSAGES=en_US.UTF-8). Wine takes
 *                               ; the formats (GetUserDefaultLocaleName)
 *                               ; from system_locale. Both take one
 *                               ; of en-US en-GB de-DE fr-FR es-ES it-IT
 *                               ; pt-BR pl-PL ru-RU ja-JP ko-KR zh-CN
 *                               ; zh-TW; default: Wine's, en-US
 *
 * Buttons: cross circle square triangle l1 r1 l2 r2 l3 r3 up down left
 * right options create touchpad. An input preset file holds only an [input]
 * section; the profile's own [input] lines override it. Unknown sections,
 * keys and values are refused, so a typo never plays with defaults.
 *
 * map = 1 in the profile's own [input] turns on the input map
 * (docs/INPUT_MAP.md): each DualSense input says what it sends, a
 * controller input, keys, the mouse or nothing, and lines such as
 *   cross = key:ctrl+s     r2 = mouse:left      r2_threshold = 30
 *   left_stick = keys      left_stick_keys = w,s,a,d
 * replace the button lines above, preset, mouse and mouse_speed. [launcher]
 * takes a map the same way (capability launcher-map); an input preset file
 * keeps the old lines.
 */
#include "pw_app_profile.h"
#include "pw_steam_view.h"
#include <stddef.h>
#include <stdint.h>

enum {
    PW_GAME_BUTTON_COUNT = 17,
    PW_GAME_DESKTOP_MIN_W = 320, PW_GAME_DESKTOP_MIN_H = 200,
    PW_GAME_DESKTOP_MAX_W = 3840, PW_GAME_DESKTOP_MAX_H = 2160,
    PW_GAME_MOUSE_SPEED_DEFAULT = 1200, PW_GAME_MOUSE_SPEED_MAX = 20000,
    PW_GAME_RUMBLE_MAX = 100,
    PW_GAME_VOLUME_MAX = 100,
    PW_GAME_WINEDEBUG_CAPACITY = 128,
    PW_GAME_DEBUG_ENV_MAX = 5, PW_GAME_DEBUG_ENV_NAME = 48, PW_GAME_DEBUG_ENV_VALUE = 96,
    PW_GAME_ENVIRONMENT_MAX = 8, PW_GAME_ENVIRONMENT_NAME = 64, PW_GAME_ENVIRONMENT_VALUE = 128,
    PW_GAME_LABEL_CAPACITY = 32,
    PW_GAME_LAUNCHER_AFTER_MAX = 3,
    PW_GAME_HELPER_PATH_CAPACITY = 260,
    PW_GAME_HELPER_WAIT_DEFAULT = 30, PW_GAME_HELPER_WAIT_MAX = 120,
};

typedef enum PwGameScaling { PW_GAME_SCALING_FIT = 0, PW_GAME_SCALING_INTEGER,
                             PW_GAME_SCALING_STRETCH } PwGameScaling;
typedef enum PwGameView { PW_GAME_VIEW_WINDOW = 0, PW_GAME_VIEW_DESKTOP } PwGameView;
typedef enum PwGameInputMode { PW_GAME_INPUT_KEYBOARD = 0, PW_GAME_INPUT_XINPUT,
                               PW_GAME_INPUT_PLAYSTATION } PwGameInputMode;
typedef enum PwGameStick { PW_GAME_STICK_NONE = 0, PW_GAME_STICK_LEFT, PW_GAME_STICK_RIGHT } PwGameStick;
typedef enum PwGameBindKind { PW_GAME_BIND_UNSET = 0, PW_GAME_BIND_NONE, PW_GAME_BIND_KEY,
                              PW_GAME_BIND_MOUSE } PwGameBindKind;

typedef struct PwGameBinding {
    uint32_t mask;      /* the DualSense button (scePadRead bit) */
    uint8_t kind;       /* PwGameBindKind */
    uint16_t code;      /* KEY: Windows virtual key; MOUSE: 0 left, 1 right, 2 middle */
} PwGameBinding;

/* The input map (docs/INPUT_MAP.md). Inputs in the order of its input
 * table; the sticks are apart. */
enum { PW_GAME_MAP_INPUTS = 18, PW_GAME_MAP_COMBO = 4, PW_GAME_MAP_STICKS = 2 };
typedef enum PwGameMapInput {
    PW_GAME_MAP_CROSS = 0, PW_GAME_MAP_CIRCLE, PW_GAME_MAP_SQUARE, PW_GAME_MAP_TRIANGLE,
    PW_GAME_MAP_L1, PW_GAME_MAP_R1, PW_GAME_MAP_L2, PW_GAME_MAP_R2, PW_GAME_MAP_L3, PW_GAME_MAP_R3,
    PW_GAME_MAP_UP, PW_GAME_MAP_DOWN, PW_GAME_MAP_LEFT, PW_GAME_MAP_RIGHT,
    PW_GAME_MAP_OPTIONS, PW_GAME_MAP_CREATE, PW_GAME_MAP_TOUCHPAD_LEFT, PW_GAME_MAP_TOUCHPAD_RIGHT,
} PwGameMapInput;
/* A button target: DEFAULT is "no line", the input's own controller input. */
typedef enum PwGameMapKind { PW_GAME_MAP_DEFAULT = 0, PW_GAME_MAP_NONE, PW_GAME_MAP_PAD,
                             PW_GAME_MAP_KEYS, PW_GAME_MAP_MOUSE } PwGameMapKind;
typedef enum PwGameMapPad {
    PW_GAME_PAD_A = 0, PW_GAME_PAD_B, PW_GAME_PAD_X, PW_GAME_PAD_Y, PW_GAME_PAD_LB, PW_GAME_PAD_RB,
    PW_GAME_PAD_LT, PW_GAME_PAD_RT, PW_GAME_PAD_LS, PW_GAME_PAD_RS, PW_GAME_PAD_DPAD_UP,
    PW_GAME_PAD_DPAD_DOWN, PW_GAME_PAD_DPAD_LEFT, PW_GAME_PAD_DPAD_RIGHT, PW_GAME_PAD_START,
    PW_GAME_PAD_BACK, PW_GAME_PAD_GUIDE, PW_GAME_PAD_TOUCHPAD, PW_GAME_PAD_COUNT
} PwGameMapPad;
/* MOUSE codes: 0 left, 1 right, 2 middle, 3 back (X1), 4 forward (X2), and
 * one wheel notch for each press. */
typedef enum PwGameMapMouse { PW_GAME_MOUSE_LEFT = 0, PW_GAME_MOUSE_RIGHT, PW_GAME_MOUSE_MIDDLE,
                              PW_GAME_MOUSE_BACK, PW_GAME_MOUSE_FORWARD, PW_GAME_MOUSE_WHEEL_UP,
                              PW_GAME_MOUSE_WHEEL_DOWN } PwGameMapMouse;
typedef struct PwGameMapTarget {
    uint8_t kind;       /* PwGameMapKind */
    uint8_t code;       /* PAD: PwGameMapPad; MOUSE: PwGameMapMouse */
    uint8_t count;      /* KEYS: 1..PW_GAME_MAP_COMBO, pressed in order */
    uint8_t keys[PW_GAME_MAP_COMBO];    /* Windows virtual keys */
} PwGameMapTarget;
typedef enum PwGameStickMode { PW_GAME_STICK_MODE_DEFAULT = 0, PW_GAME_STICK_MODE_PAD_LEFT,
                               PW_GAME_STICK_MODE_PAD_RIGHT, PW_GAME_STICK_MODE_DPAD,
                               PW_GAME_STICK_MODE_KEYS, PW_GAME_STICK_MODE_MOUSE,
                               PW_GAME_STICK_MODE_WHEEL, PW_GAME_STICK_MODE_NONE } PwGameStickMode;
typedef enum PwGameCurve { PW_GAME_CURVE_LINEAR = 1, PW_GAME_CURVE_SQUARED = 2,
                           PW_GAME_CURVE_CUBED = 3 } PwGameCurve;
/* After parsing, mode and every tuning value are resolved: a missing line
 * holds its default. */
typedef struct PwGameMapStick {
    uint8_t mode;       /* PwGameStickMode, never DEFAULT once parsed */
    uint8_t deadzone, outer, curve;     /* percent, percent, PwGameCurve */
    uint32_t speed;     /* mouse: pixels a second; wheel: notches a second */
    uint8_t invert_x, invert_y;
    uint8_t keys[4];    /* keys mode: up, down, left, right; 0 for none */
} PwGameMapStick;
typedef struct PwGameMap {
    int on;                                         /* map = 1 */
    PwGameMapTarget inputs[PW_GAME_MAP_INPUTS];     /* in PwGameMapInput order */
    uint8_t threshold[2];       /* l2, r2: percent, 0 for the DualSense's own click */
    PwGameMapStick stick[PW_GAME_MAP_STICKS];       /* left, right */
    uint64_t seen;              /* the lines read, for repeats and the checks */
} PwGameMap;

typedef struct PwGameInput {
    PwGameInputMode mode;
    PwGameStick mouse;
    uint32_t mouse_speed;
    uint32_t rumble;    /* percent of the game's vibration, 0..PW_GAME_RUMBLE_MAX */
    PwGameStick keyboard_stick;      /* digital key presses from this stick */
    uint8_t stick_deadzone;          /* percent, 5..70 */
    uint8_t stick_keys_set;          /* directions explicitly set by this profile/preset */
    uint16_t stick_keys[4];          /* up, down, left, right; defaults to W, S, A, D */
    PwGameBinding bindings[PW_GAME_BUTTON_COUNT];   /* in PW_GAME_BUTTON order */
    char preset[PW_APP_ID_CAPACITY];
    char player2[PW_APP_ID_CAPACITY];   /* the second pad's preset, profile only */
    uint32_t set;       /* which of mode/mouse/mouse_speed/rumble/keyboard_stick/stick_deadzone a file set (overlay) */
    PwGameMap map;      /* map = 1: the input map, profile only */
} PwGameInput;

/* [display] hud: what the driver's performance overlay shows (wine/ps5/pw_hud.h). */
typedef enum PwGameHud {
    PW_GAME_HUD_OFF = 0,
    PW_GAME_HUD_FPS = 1,
    PW_GAME_HUD_FRAMETIMES = 2,
    PW_GAME_HUD_FULL = 3,
} PwGameHud;

typedef struct PwGameDisplay {
    uint32_t width, height;     /* 0x0: the driver's default */
    PwGameScaling scaling;
    PwGameView view;            /* window by default: a small game fills the TV */
    int show_fps;               /* the graphics backend's frame-rate counter */
    int menu;                   /* the in-game menu (pw_game_menu) */
    uint32_t framegen;          /* pictures per game frame, 2..4; 0 off (PW_FRAMEGEN) */
    uint32_t fps_counter;       /* the driver draws the frame rate (PW_FRAMEGEN_COUNTER) */
    PwGameHud hud;              /* the driver's performance overlay (PW_HUD); off by default */
    uint32_t refresh;           /* the output's rate: 60 or 120 */
    uint32_t frame_rate;        /* a cap: 0 (none), 120, 60, 40 or 30 */
    int opengl_thread;          /* parsed but unused since Zink */
} PwGameDisplay;

/* [runtime] cpu: the CPU backend a 32-bit game runs under. */
typedef enum PwGameCpu {
    PW_GAME_CPU_DEFAULT = 0,    /* native */
    PW_GAME_CPU_NATIVE = 1,
    PW_GAME_CPU_TRANSLATOR = 2,
} PwGameCpu;

typedef struct PwGameRuntime {
    int thread_scheduling;      /* WINE_PS5_SCHED=1 */
    PwGameCpu cpu;
    int shared_input;           /* PW_INPUT_SHARED_FAST=1 */
    int fast_clock;             /* the title calibrates the TSC, then sets
                                   PW_QPC_TSC_VALIDATED and PW_QPC_TSC_HZ */
    int version;                /* [runtime] version: 1 (also when unset) or 2;
                                   whose defaults the title applies */
    const char *system_locale;  /* LC_CTYPE value, static; NULL when unset */
    const char *user_locale;    /* LC_MESSAGES value, static; NULL when unset */
} PwGameRuntime;

/* [audio]: the game's volume and whether it hears the microphone. */
typedef struct PwGameAudio {
    uint32_t volume;            /* percent of the mix, 0..PW_GAME_VOLUME_MAX */
    int microphone;             /* 1: Wine lists the microphone */
} PwGameAudio;

/* A variable of Wine's environment; both strings are static. */
typedef struct PwGameEnv { const char *name, *value; } PwGameEnv;

/* [debug] env = NAME=VALUE: one extra variable for Wine's environment. */
typedef struct PwGameDebugEnv {
    char name[PW_GAME_DEBUG_ENV_NAME];
    char value[PW_GAME_DEBUG_ENV_VALUE];
} PwGameDebugEnv;
/* [environment] NAME = value: one more variable for this game. */
typedef struct PwGameEnvironmentEntry {
    char name[PW_GAME_ENVIRONMENT_NAME];
    char value[PW_GAME_ENVIRONMENT_VALUE];
} PwGameEnvironmentEntry;
enum { PW_GAME_RUNTIME_ENV_MAX = 4, PW_GAME_CPU_ENV_MAX = 2, PW_GAME_GRAPHICS_ENV_MAX = 4,
       PW_GAME_CLOCK_ENV_MAX = 2, PW_GAME_DISPLAY_ENV_MAX = 2, PW_GAME_VERSION_ENV_MAX = 1 };

typedef struct PwGameProfile {
    PwAppProfile app;
    PwGameDisplay display;
    PwGameInput input;          /* this profile's own [input] lines */
    int has_launcher;           /* [launcher]: starts through a launcher */
    int launcher_chain_off;     /* [launcher] chain = off: only the touchpad switch, the game starts on [input] */
    unsigned launcher_chain_hops; /* [launcher] chain_hops: 0 when absent (PW_GAME_CHAIN_HOPS_MAX) */
    unsigned launcher_after;    /* [launcher] after = N: the launcher is the program the chain runs after N, 0 the first */
    PwGameInput launcher_input; /* [launcher]: the launcher's input */
    char launcher_label[PW_GAME_LABEL_CAPACITY], game_label[PW_GAME_LABEL_CAPACITY];
    int has_helper;             /* [helper]: a second program beside the game */
    char helper_program[PW_GAME_HELPER_PATH_CAPACITY];  /* a Windows path */
    char helper_ready[PW_GAME_HELPER_PATH_CAPACITY];    /* below drive_c, '/' separated; empty for none */
    uint32_t helper_wait;       /* seconds to wait for helper_ready */
    int helper_identity_launcher;  /* [helper] identity = launcher: the game's required storefront launcher */
    /* [steam] install_dir: the game's folder in steamapps\common, where the
     * title shows it to Wine (pw_steam_view.h); empty for none. */
    char steam_install_dir[PW_STEAM_INSTALL_DIR_CAPACITY];
    /* [debug] winedebug: WINEDEBUG for this game, empty for the title's. */
    char winedebug[PW_GAME_WINEDEBUG_CAPACITY];
    PwGameDebugEnv debug_env[PW_GAME_DEBUG_ENV_MAX];    /* [debug] env lines */
    size_t debug_env_count;
    /* [environment] lines, in file order */
    PwGameEnvironmentEntry environment[PW_GAME_ENVIRONMENT_MAX];
    size_t environment_count;
    PwGameRuntime runtime;      /* [runtime], everything off by default */
    PwGameAudio audio;          /* [audio]: full volume, microphone on by default */
} PwGameProfile;

/* Parse a whole profile. [application] must come first; [display],
 * [input], [launcher], [helper], [audio], [debug], [runtime] and [environment] are optional, once each.
 * PW_OK or a PW_ERR_* status. */
int pw_game_profile_parse(const uint8_t *bytes, size_t length, PwGameProfile *profile);
/* The variables runtime sets in Wine's environment, into env, which has
 * room for PW_GAME_RUNTIME_ENV_MAX; how many. fast_clock is not among them:
 * its frequency is measured at launch (src/pw_tsc_calibrate.h), and the
 * title adds up to PW_GAME_CLOCK_ENV_MAX variables itself. */
size_t pw_game_runtime_env(const PwGameRuntime *runtime, PwGameEnv *env);
/* Whether the program a title starts at exec-chain depth `depth` (0 for the
 * profile's executable) is the launcher, which starts on the [launcher] lines:
 * the program after `after` others, with [launcher] and its chain on. */
int pw_game_launcher_input_at(const PwGameProfile *profile, unsigned depth);
/* The profile's version, 1 when it has no [runtime] version line. */
int pw_game_profile_version(const PwGameProfile *profile);

/* The longest exec chain: a start that came from chain=N with N at the limit
 * hands Wine no chain, which ends a loop of programs starting each other. */
enum { PW_GAME_CHAIN_HOPS_MAX = 4 };
/* Whether a start at chain depth `depth` (0 for the title's own start, N for
 * one that came from chain=N) records a program it starts for the next
 * restart: only through [launcher] without chain = off, below chain_hops. */
int pw_game_launcher_chains(const PwGameProfile *profile, unsigned depth);
/* The variables that keep a version 1 profile's defaults on a newer driver,
 * into env, which has room for PW_GAME_VERSION_ENV_MAX; how many. Version 1
 * keeps pixel shaders in wave64 (RADV_PS5_PS_WAVE64=1) unless the profile
 * asks for pswave32 in RADV_PERFTEST or sets RADV_PS5_PS_WAVE64 itself;
 * version 2 takes the driver's defaults (wave32) and adds nothing. */
size_t pw_game_version_env(const PwGameProfile *profile, PwGameEnv *env);
/* Whether a game runs on the native WoW64 CPU: only 32-bit games; [runtime]
 * cpu when set, else native. OpenGL games draw through Zink, whose Vulkan
 * calls the batching covers like DXVK's. */
int pw_game_cpu_native(const PwGameProfile *profile);
/* The variables that select the native CPU, which always comes with Vulkan
 * batching (WINE_PS5_WOW64_CPU, PW_VK_BATCH), into env, which has room for
 * PW_GAME_CPU_ENV_MAX; how many (0 for the translator). */
size_t pw_game_cpu_env(const PwGameProfile *profile, PwGameEnv *env);

/* Graphics-specific environment, at most PW_GAME_GRAPHICS_ENV_MAX entries.
 * graphics = opengl (or zink) selects GALLIUM_DRIVER=zink and
 * PW_VK_DEFER_DESCRIPTORS=1 (unless [debug] env sets that variable, the
 * opt-out), with Mesa's FPS HUD when show_fps is on; the launcher installs the architecture's Zink
 * provider from win/mesa-zink/{i386-windows,x86_64-windows} and refuses the
 * launch when it is missing. */
size_t pw_game_graphics_env(const PwGameProfile *profile, PwGameEnv *env);
/* The video output's variables, into env, which has room for
 * PW_GAME_DISPLAY_ENV_MAX; how many (always both). PS5_VIDEOOUT_REFRESH is
 * "60" or "120" ([display] refresh), PS5_VIDEOOUT_FRAME_RATE the
 * frame_rate ("0" for no cap). The Vulkan driver's video output reads
 * both; Wine reports the refresh as its display mode's rate (patch 0949). */
size_t pw_game_display_env(const PwGameDisplay *display, PwGameEnv *env);
/* The [debug] env variables, into env, which has room for
 * PW_GAME_DEBUG_ENV_MAX; how many. The strings live in profile. */
size_t pw_game_debug_env(const PwGameProfile *profile, PwGameEnv *env);
/* The [environment] variables, into env, which has room for
 * PW_GAME_ENVIRONMENT_MAX; how many, in file order. The strings live in
 * profile. The title sets them after its own variables. */
size_t pw_game_environment_env(const PwGameProfile *profile, PwGameEnv *env);
/* Whether [environment] has PW_NSIPROXY_DISABLE = 1. */
int pw_game_nsiproxy_disabled(const PwGameProfile *profile);
/* The WINE_NTOSKRNL_HOSTED value for this game, or NULL for none: in the
 * pad modes (xinput, playstation) "1", the controller's HID drivers then
 * nsiproxy, or "winebus", the HID drivers alone, with PW_NSIPROXY_DISABLE;
 * in the other modes "nsiproxy" for a 64-bit game, none for a 32-bit one or
 * with PW_NSIPROXY_DISABLE. */
const char *pw_game_ntoskrnl_hosted(const PwGameProfile *profile, int pad_mode);
/* An input with nothing bound, keyboard mode, no pointer, full rumble. */
void pw_game_input_init(PwGameInput *input);
/* Parse an input preset file (one [input] section, no preset= line) into
 * input, overriding what it sets. PW_OK or a PW_ERR_* status. */
int pw_game_input_parse(const uint8_t *bytes, size_t length, PwGameInput *input);
/* Apply what overrides sets on top of base (a preset under a profile). */
void pw_game_input_overlay(PwGameInput *base, const PwGameInput *overrides);
/* After the overlays: an input that sets no mode, binds no button and moves
 * no pointer is in xinput mode, so a game with gamepad support reads the
 * DualSense while the keyboard and mouse keep working. */
void pw_game_input_default_mode(PwGameInput *input);
/* The target an input of the map sends: its line's, or for no line its own
 * controller input in that mode (docs/INPUT_MAP.md, "A missing line"). */
PwGameMapTarget pw_game_map_target(const PwGameMap *map, size_t input, PwGameInputMode mode);
/* The DualSense bit of button index i (PW_GAME_BUTTON order), 0 if none. */
uint32_t pw_game_button_mask(size_t index);
#endif
