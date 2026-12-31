# Controls

A game can use the DualSense, a USB keyboard and mouse, and an optional USB
joystick together. An input preset controls how the DualSense behaves.

## USB keyboard and mouse

Plug them into the PS5 and they work in every game, alongside the
controller. You can plug them in after the game has started; the app looks
for them every few seconds. The PS5 gives an app two keyboards, and the game
receives the keys of both: some mice and wireless receivers count as a
keyboard too. The game receives left and right Ctrl, Shift,
Alt and Windows keys separately, even when pressed alone. The mouse moves
the same pointer the DualSense's stick does. Its left, right and middle
buttons and the two side buttons (Windows X1 and X2) reach the game. The
vertical mouse wheel is forwarded as Windows wheel input (one detent is 120
units). Horizontal scrolling and Logitech-specific gestures are not yet
supported.

## USB controllers (experimental)

Connect controllers before starting the game. USB forwarding is off unless
the game profile includes a selection. To try up to four compatible devices
in addition to the emulated pads, use

```ini
[debug]
env = PW_USB_HID=auto
```

To restrict discovery, replace `auto` with one to four distinct vendor and
product pairs in priority order, for example `1209:4F54,CAFE:4C10`. A pair
selects all matching units within the limit. Identical units without unique
serials can change order on restart. Reconnect and restart after unplugging.
The game starts once the forwarded controllers are ready, so a game that
looks for controllers only at start finds them; that wait shares the
one-second limit for the emulated pads.

A HID device's original reports go to HID, DirectInput and Raw Input. XInput-only games
cannot see them. Output, feature reports and force feedback are unsupported.
Use a single joystick or gamepad HID interface with interrupt input. An
interface that declares a boot mouse or keyboard is used when its report is a
joystick or gamepad, as some radios' is, unless it is in the boot protocol.
Devices with multiple HID interfaces or protected controls are skipped. The
log names each forwarded device, and each device skipped while devices are
checked, with the reason (`PS5: USB 2ca3:1021 skipped: ...`).

Both modes exclude all Sony devices (including unrelated models), busy
interfaces and layouts with vendor-defined fields, which PlayStation-style
pads carry. PlayStation 3 instruments in their legacy mode (12ba:0100,
0120, 0140, 0200 and 0210) keep their vendor fields: the system does not
read them as pads. The system reports an active driver on every HID device, a test
radio included, so the driver alone excludes nothing. There is no reliable
mapping from pad handles to USB identities: a third-party pad with a plain
joystick layout that the system also reads can show up twice.

### Xbox 360 controllers

A wired Xbox 360 controller, and a guitar, drum kit or other device that
works as one (USB interface class ff/5d/01, with no HID interface), is a
game controller of its own: XInput reads it, and HID, DirectInput and Raw
Input see it as an Xbox 360 controller, like the DualSense. It takes the
highest free controller number (4, then 3 and 2), so the signed-in users'
DualSenses keep theirs, and its ring lights that number. XInput reports its
own vendor and product IDs and its subtype, so a game finds a guitar or a
drum kit as one. The game's rumble reaches its motors at the profile's
rumble strength; one with no output endpoint reports no force feedback. At
most three are used. With PlayStation controllers
(`WINE_PS5_PAD=dualshock4`) none is used, and the game's log says why.
Wireless receivers and Xbox One and Series controllers are not supported.

## The DualSense

Each game's profile names a preset, a small text file in
`/data/prospero-win/input/`. There are two kinds.

### Keyboard and mouse games

Most older PC games expect a keyboard and mouse, so the preset turns the
DualSense into one: each button becomes a key or a mouse button, and a stick
can move the pointer. This is Warcraft III's (`warcraft3.input`):

```ini
; Warcraft III on the DualSense. Comments go on their own lines.
[input]
mode = keyboard
; the left stick moves the pointer, at the default speed (up to 20000)
mouse = left_stick
mouse_speed = 1200
cross = mouse_left
circle = mouse_right
; attack and stop
square = a
triangle = s
r1 = tab
l1 = alt
; the d-pad scrolls the map
up = up
down = down
left = left
right = right
; the game menu
options = f10
create = escape
touchpad = space
```

- **Buttons:** `cross`, `circle`, `square`, `triangle`, `l1`, `r1`, `l2`,
  `r2`, `l3`, `r3`, `up`, `down`, `left`, `right`, `options`, `create`,
  `touchpad`.
- **What they can send:**
  - a letter or a digit;
  - `f1` to `f24`;
  - `space`, `enter`, `escape`, `tab`, `backspace`, `shift`, `ctrl`, `alt`,
    `pause`, `pageup`, `pagedown`, `home`, `end`, `insert`, `delete`, the
    arrows (`up`, `down`, `left`, `right`), and `semicolon`, `equals`,
    `comma`, `minus`, `period`, `slash`, `backquote`, `lbracket`,
    `backslash`, `rbracket`, `quote`;
  - any Windows key code as `vk:0xNN`;
  - `mouse_left`, `mouse_right` or `mouse_middle`;
  - `none`.
- **`mouse`:** `left_stick`, `right_stick` or `none`.
- **`keyboard_stick`:** `left_stick`, `right_stick` or `none`. Some games
  read the keyboard for movement and cannot be told to use a stick axis, so
  a stick does nothing in them. This one presses the four direction keys
  instead, which lets the other stick stay on the pointer:

  ```ini
  ; the left stick walks (W/A/S/D), the right stick aims
  keyboard_stick = left_stick
  mouse = right_stick
  stick_deadzone = 25
  ```

- **`stick_up`, `stick_down`, `stick_left`, `stick_right`:** the keys
  `keyboard_stick` sends, from the same list the buttons use. They default
  to `w`, `s`, `a` and `d`; set them to the arrows for a game that walks
  with those instead.
- **`stick_deadzone`:** how far the stick must be pushed before a key is
  sent, as a percentage of full deflection, `5` to `70` (default `25`). A
  direction already held is kept slightly past the release point, so a stick
  resting on the edge does not tap the key.

`mouse.input` is a starting point for games played with the mouse alone.

### The input map

With `map = 1` in a profile's `[input]` section, each DualSense input can
send a controller button, a key or a combination of keys, a mouse button or
the wheel, or nothing. A stick can be a controller stick, the d-pad, four
keys, the pointer or the wheel, each with its own dead zone, curve and speed,
and a trigger can be a button at a pull threshold. An input the map sends
somewhere else no longer reaches the game's controller. See
[INPUT_MAP.md](INPUT_MAP.md) for the lines and for templates that match the
presets above.

### Xbox controller games

Games from the Xbox 360 era and later read a controller through XInput. With
`mode = xinput` the DualSense is the game's first Xbox controller:

| DualSense | Xbox |
| --- | --- |
| Cross, Circle, Square, Triangle | A, B, X, Y |
| L1, R1 | LB, RB |
| L2, R2 | LT, RT (analog) |
| L3, R3 | stick clicks |
| Options | Start |
| Create | Back |
| touchpad click, left half | Back |
| touchpad click, right half | Guide (the Xbox button) |
| sticks, d-pad | sticks, d-pad |

The touchpad's left half gives Back without Create, whose press also opens
the PS5's capture menu; the half is the one the click began on. Rumble
works: the game's vibration drives the DualSense's motors. `rumble = 50` in `[input]` makes it half as strong, and
`rumble = 0` turns it off (0 to 100, default 100). The
`gamepad.input` preset is exactly this. You can still add button lines in an
XInput preset to send keys as well.

A profile that binds no button, moves no pointer and sets no `mode` gets
`mode = xinput` on its own: a game with gamepad support reads the DualSense,
and the keyboard and mouse keep working. Games built on SDL2 (Half-Life's
25th-anniversary build, for one) look for controllers through raw input
first, which Wine on the PS5 doesn't have, and then skip XInput; in xinput
mode the app sets `SDL_JOYSTICK_RAWINPUT=0` for them, and they find the
DualSense as an XInput controller. On the console, XInput reports both
sticks over their full range, the triggers and the buttons, and Half-Life's
SDL2 opens it as a game controller.

### PlayStation controller games

Some games pick their button prompts from the controller they find, and show
Xbox prompts with `mode = xinput`. With `mode = playstation` the game finds a
wired DualShock 4 instead, with the controller's own HID reports: games that
read a PlayStation controller (SDL2's HIDAPI driver, Unity's Input System)
show PlayStation buttons.

| DualSense | DualShock 4 |
| --- | --- |
| every button, the sticks and the triggers | the same |
| Create | Share |
| touchpad click (anywhere) | touchpad click |
| a finger on the touchpad | the first touch point |

As on Windows with a DualShock 4 alone, XInput reports no controller, so a
game that reads only Xbox controllers sees none: choose this mode only for
games that show PlayStation buttons. Rumble and `rumble = 0-100` work as in
xinput mode; motion reads as a still controller, and the PS button stays the
console's. Bindings, the pointer stick, the in-game menu and the two-finger
keyboard work as in xinput mode. The other signed-in users' controllers are
DualShock 4s as well, each only while it is connected, as in the next section
but one.

### DirectInput

Games that read a controller through DirectInput (many games from before
2005 or so) don't see the DualSense yet. Play them with a keyboard-and-mouse
preset instead. Keyboard and mouse input through DirectInput should work,
since it comes from the same place as normal Windows input, but it hasn't
been tested.

### More players with controllers

In xinput mode, the DualSenses of the other PS5 users who are signed in
(a second account or a guest) are the game's XInput controllers 1, 2 and
3, beside the first player's controller 0, and each one connected is also a
HID gamepad, for games that read DirectInput, winmm, Raw Input or
Windows.Gaming.Input. A game's split screen or local multiplayer finds them
as it would on a PC. Users signed in when the game starts are opened at
once. One who signs in later is found once the game looks for controllers:
it asks XInput for a second one, or opens a HID gamepad, which most games do
at start or when a player presses a button on the menu. A game that does
neither never looks for other users. A game that lists HID gamepads only once
at start (Metal Slug 3, for one) doesn't get a controller back that turned off
during the game, nor find one connected later, until it is started again.
Windows.Gaming.Input also looks only once, at start, in a title. Sign in and
turn on the other controllers before starting such a game.
Each player's controller rumbles on
its own, at the profile's `rumble` strength. A user who signs in while the
game runs is found within two seconds and keeps the same controller until
they sign out. A controller that fails to open is tried again only after
that user signs out and in.
Buttons, the pointer and closing the game stay the first player's. While
the in-game menu or the keyboard is open, and under a launcher's preset
that is not xinput, the other controllers read idle. A profile
with a `player2` preset (below) gives the second player keys instead, and
then no other controllers are opened.

### A second player

A game that two people play on one PC keyboard, each with their own keys,
can give the second player a DualSense too. The profile names a second
keyboard preset in its `[input]` section:

```ini
[input]
preset = atomic-bomberman
player2 = atomic-bomberman-p2
```

The second DualSense has to be signed in as another PS5 user (a second
account or a guest): the app opens the pad of a signed-in user other than
the one who started it, and looks again every few seconds while there is
none, so the second player can sign in after the game has started. With
more users signed in, a pick that shows no controller for a few seconds,
or loses it, makes way for the next user. Its buttons send keys through
`player2`'s preset only: it never acts as an Xbox controller, the preset's
mouse buttons and `mouse` stick are ignored, and closing the game with
Options + Create stays the first player's.

## Closing a game

Hold **Options + Create** for three seconds on the DualSense (games use
Start + Select together, so a short press never closes). The game is asked
to close as with Alt+F4, and you return to the launcher; if it doesn't close
within a few seconds, the app leaves it. From a keyboard, Alt+F4 or the
game's own quit option do the same.

## The in-game menu

A profile with `menu = true` in its `[display]` section opens prospero-win's
menu over the game when you press **L3 + R3** (both sticks) together. While
it is open the game sees the DualSense idle: the d-pad moves the cursor,
Cross picks a line and Circle or L3 + R3 closes it. Buttons still held as it
closes stay away from the game until you let go of them. Closing the game
with Options + Create works with the menu open.

DXVK's HUD draws the menu, so it appears in Direct3D games only, and only
with the DXVK build that has the `menu` item (`2.6.2-prospero3` and later;
an older DXVK draws nothing, and the pad is still the menu's while it is
open). Its lines are **Keyboard input**, which opens the console's keyboard
(below), and **Close**.

## The console's keyboard

Click the touchpad with **two fingers** in a game and the PS5's own
on-screen keyboard opens over it, the same one the console shows for a
search box. Write with the DualSense or with a USB keyboard, accept, and
the line is typed into the game as key presses, with Enter at the end — a
chat line or a console command arrives as it would from a PC keyboard.
Cancelling types nothing.

The two-finger click never reaches the game, not even for a moment: the
pad says how many fingers made a click in the click itself, so nothing
has to wait for a second button, and a one-finger click is the game's as
before (Back or Guide, or the preset's key). The game sees the DualSense
idle while the keyboard is up, and the buttons still down when it closes
stay away from it until you let go of them. A USB keyboard types into the
console's keyboard while it is up, not into the game.

The line is typed a key at a time, each held down for one tick (16 ms), so
a game that reads its keyboard once a frame sees every key, and a letter
typed twice in a row is let go in between: a 20-character line takes about
a third of a second, the longest (255) about four. Characters a US
keyboard has no key for (accents, for instance) are skipped: the rest of
the line is still typed. The in-game menu's "Keyboard input" opens the same
keyboard; it is shown only when the console's keyboard is available.

The keyboard is the system's, drawn and driven by the console. Its module
is loaded when the app starts (system modules have to be, before the app
gets its data folder), and the log's `preload libSceImeDialog` line says
how much flexible memory that took; the rest of the dialog's setup waits
for the first time the keyboard is opened. A firmware that refuses it to
this app leaves everything else as it is; the run's log says `osk=` and
what the system answered.

## Writing a preset

A profile can name a preset (`preset = warcraft3` in its `[input]` section)
and change parts of it: any line in the profile's own `[input]` section wins
over the preset's. Put new presets in `/data/prospero-win/input/`, and
consider sharing them in
[prospero-win-profiles](https://github.com/mpereiraesaa/prospero-win-profiles).
