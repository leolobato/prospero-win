/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_USB_HID_H
#define PW_USB_HID_H
#include <stdint.h>

/* One opt-in interface. The bus owns it from start to stop. A HID
 * interface is input only. An Xbox 360 interface (class ff/5d/01) has no
 * descriptor: it sends one fixed 20-byte state report and takes LED and
 * rumble messages. */
enum { PW_USB_LIMIT = 4, PW_USB_PACKET_MAX = 1024, PW_USB_DESCRIPTOR_MAX = 4096 };
enum { PW_USB_XUSB_REPORT = 20, PW_USB_XUSB_GAMEPAD = 1 };

typedef struct PwUsbHid {
    uint16_t vid, pid, version, length;
    uint8_t descriptor[PW_USB_DESCRIPTOR_MAX];
    uint16_t report_bytes[256], packet_size;
    uint8_t interface_number, endpoint;
    struct PwUsbReader *reader;
    void *handle;
    int (*interrupt)(void *, uint8_t, uint8_t *, int, int *, unsigned);
    int (*active)(void *, int);
    int (*release)(void *, int);
    void (*close)(void *);
    uint64_t identity;
    unsigned timeouts, short_reads, unknown_ids, saturated, dropped, delivered;
    uint8_t application, persistent, revoked;
    uint8_t driver; /* KernelDriverActive when claimed: 0 or 1 */
    uint8_t xusb;    /* 1: an Xbox 360 interface, with no HID descriptor (length 0) */
    uint8_t subtype; /* its XInput subtype (XINPUT_DEVSUBTYPE_*), from its class descriptor */
    uint8_t out_endpoint; /* its interrupt OUT endpoint, or 0 */
    struct PwUsbWriter *writer;
    unsigned unwritten; /* messages the device refused or timed out */
} PwUsbHid;

/* An Xbox 360 state report in XINPUT_GAMEPAD terms: the buttons use the
 * same bits, y grows upwards. */
typedef struct PwUsbXusbState {
    uint16_t buttons;
    uint8_t left_trigger, right_trigger;
    int16_t thumb_lx, thumb_ly, thumb_rx, thumb_ry;
} PwUsbXusbState;

typedef struct PwUsbSet {
    PwUsbHid devices[PW_USB_LIMIT];
    unsigned count;
    void (*exit)(void);
} PwUsbSet;

typedef void (*PwUsbSkip)(uint16_t vid, uint16_t pid, const char *reason);
/* Invalid selectors and Off make no USB calls. The set outlives all bus devices. */
unsigned pw_usb_hid_open_all(PwUsbSet *set, const char *selection, PwUsbSkip skip);
/* The same, taking at most xusb_max Xbox 360 interfaces (0: none); one
 * left out is skipped before its claim, so its place goes to another device. */
unsigned pw_usb_hid_open_with(PwUsbSet *set, const char *selection, PwUsbSkip skip, unsigned xusb_max);
void pw_usb_set_close(PwUsbSet *set);
/* The USB bytes, including any report ID. Zero on idle, negative on failure. */
int pw_usb_hid_read(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX]);
/* Start on first poll. Return pending reports in order before removal.
 * The bus serializes poll and close. Never mix with synchronous reads. */
int pw_usb_hid_poll(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX]);
void pw_usb_hid_close(PwUsbHid *hid);
/* 1 and the state when report is an Xbox 360 state report, else 0. */
int pw_usb_xusb_state(const uint8_t *report, int length, PwUsbXusbState *state);
/* Xbox 360 output, sent by a thread of its own and never waited for: the
 * newest rumble (motor speeds 0..255) and the LED pattern (6..9 lights
 * quadrant 1..4). A failed message never removes the device. Close stops
 * motors still running. Ignored without an OUT endpoint. */
void pw_usb_xusb_rumble(PwUsbHid *hid, uint8_t left, uint8_t right);
void pw_usb_xusb_led(PwUsbHid *hid, uint8_t pattern);
#endif
