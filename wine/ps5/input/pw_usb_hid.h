/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_USB_HID_H
#define PW_USB_HID_H
#include <stdint.h>

/* One opt-in, input-only interface. The bus owns it from start to stop. */
enum { PW_USB_PACKET_MAX = 1024, PW_USB_DESCRIPTOR_MAX = 4096 };

typedef struct PwUsbHid {
    uint16_t vid, pid, version, length;
    uint8_t descriptor[PW_USB_DESCRIPTOR_MAX];
    uint16_t report_bytes[256], packet_size;
    uint8_t interface_number, endpoint;
    struct PwUsbReader *reader;
    void *handle;
    int (*interrupt)(void *, uint8_t, uint8_t *, int, int *, unsigned);
    int (*release)(void *, int);
    void (*close)(void *);
    void (*exit)(void);
} PwUsbHid;

/* A single exact VID:PID in hex. No selection, no USB calls. */
int pw_usb_hid_open(PwUsbHid *hid, const char *selection);
/* The USB bytes, including any report ID. Zero on idle, negative on failure. */
int pw_usb_hid_read(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX]);
/* Start on first poll. Return pending reports in order before removal.
 * The bus serializes poll and close. Never mix with synchronous reads. */
int pw_usb_hid_poll(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX]);
void pw_usb_hid_close(PwUsbHid *hid);
#endif
