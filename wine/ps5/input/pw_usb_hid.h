/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_USB_HID_H
#define PW_USB_HID_H
#include <stdint.h>

/* One opt-in, input-only interface. The bus owns it from start to stop. */
enum { PW_USB_LIMIT = 4, PW_USB_PACKET_MAX = 1024, PW_USB_DESCRIPTOR_MAX = 4096 };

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
} PwUsbHid;

typedef struct PwUsbSet {
    PwUsbHid devices[PW_USB_LIMIT];
    unsigned count;
    void (*exit)(void);
} PwUsbSet;

typedef void (*PwUsbSkip)(uint16_t vid, uint16_t pid, const char *reason);
/* Invalid selectors and Off make no USB calls. The set outlives all bus devices. */
unsigned pw_usb_hid_open_all(PwUsbSet *set, const char *selection, PwUsbSkip skip);
void pw_usb_set_close(PwUsbSet *set);
/* The USB bytes, including any report ID. Zero on idle, negative on failure. */
int pw_usb_hid_read(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX]);
/* Start on first poll. Return pending reports in order before removal.
 * The bus serializes poll and close. Never mix with synchronous reads. */
int pw_usb_hid_poll(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX]);
void pw_usb_hid_close(PwUsbHid *hid);
#endif
