/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_usb_hid.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

int sceSysmoduleGetModuleHandleInternal(uint32_t id, int32_t *module);
int sceKernelDlsym(int32_t module, const char *name, void **address);

typedef int (*Control)(void *, uint8_t, uint8_t, uint16_t, uint16_t, uint8_t *, uint16_t, unsigned);
typedef struct UsbApi {
    int (*init)(void);
    int (*list)(void ***);
    void (*unlist)(void **, int);
    int (*describe)(void *, void *);
    int (*open)(void *, void **);
    Control control;
    int (*claim)(void *, int);
} UsbApi;

static int load(UsbApi *api, PwUsbHid *hid)
{
    int32_t module = -1;

    /* Preloaded by the title. Only after the data grant can it resolve
     * the functions and see /dev/usb. */
    if (sceSysmoduleGetModuleHandleInternal(0xb7, &module) || module < 0) {
        module = -1;
        if (sceSysmoduleGetModuleHandleInternal(0x800000b7u, &module) || module < 0) return 0;
    }
#define RESOLVE(field, name) do { \
    void *p = NULL; \
    if (sceKernelDlsym(module, "sceUsbd" #name, &p) || !p) return 0; \
    memcpy(&(field), &p, sizeof(p)); \
} while (0)
    RESOLVE(api->init, Init);
    RESOLVE(api->list, GetDeviceList);
    RESOLVE(api->unlist, FreeDeviceList);
    RESOLVE(api->describe, GetDeviceDescriptor);
    RESOLVE(api->open, Open);
    RESOLVE(api->control, ControlTransfer);
    RESOLVE(api->claim, ClaimInterface);
    RESOLVE(hid->interrupt, InterruptTransfer);
    RESOLVE(hid->release, ReleaseInterface);
    RESOLVE(hid->close, Close);
    RESOLVE(hid->exit, Exit);
#undef RESOLVE
    return 1;
}

static int hex4(const char *s, uint16_t *value)
{
    unsigned v = 0;
    for (unsigned i = 0; i < 4; i++) {
        unsigned c = s[i];
        if (c >= '0' && c <= '9') v = v * 16 + c - '0';
        else if (c >= 'a' && c <= 'f') v = v * 16 + c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = v * 16 + c - 'A' + 10;
        else return 0;
    }
    *value = (uint16_t)v;
    return 1;
}

static uint16_t le16(const uint8_t *p) { return p[0] | (uint16_t)p[1] << 8; }

/* Leave axis/button interpretation to Wine. Check one Generic Desktop
 * joystick/gamepad application, and count input bits per ID so a padded
 * endpoint or a short transfer cannot overrun or truncate a HID report.
 * Decline layouts we cannot account for (long items, global push/pop). */
static int reports(PwUsbHid *hid)
{
    uint32_t page = 0, usage = 0, size = 0, count = 0, id = 0;
    unsigned depth = 0, apps = 0, inputs = 0;
    uint16_t *bits = hid->report_bytes;

    memset(bits, 0, sizeof(hid->report_bytes));
    for (unsigned i = 0; i < hid->length;) {
        unsigned tag = hid->descriptor[i++], n = tag & 3;
        uint32_t v = 0;
        if (n == 3) n = 4;
        if (tag == 0xfe || n > hid->length - i) return 0;
        for (unsigned j = 0; j < n; j++) v |= (uint32_t)hid->descriptor[i++] << (8 * j);
        switch (tag & 0xfc) {
        case 0x04: page = v; break;
        case 0x08:
            if (!depth) {
                if (usage || v > 0xffff || page != 1) return 0;
                usage = v;
            }
            break;
        case 0xa0:
            if (!depth && (apps++ || v != 1 || (usage != 4 && usage != 5))) return 0;
            depth++;
            break;
        case 0xc0:
            if (!depth) return 0;
            depth--;
            break;
        case 0x74: size = v; break;
        case 0x94: count = v; break;
        case 0x84:
            if (!v || v > 255 || bits[0]) return 0;
            id = v;
            break;
        case 0xa4: case 0xb4: return 0;
        case 0x80:
            if (!depth || !size || size > 32 || !count || count > PW_USB_PACKET_MAX * 8 ||
                bits[id] + size * count > PW_USB_PACKET_MAX * 8) return 0;
            bits[id] += size * count;
            inputs++;
            break;
        }
        if (!(tag & 0x0c)) usage = 0; /* main items consume local usages */
    }
    for (unsigned i = 0; i < 256; i++) {
        if (!bits[i]) continue;
        bits[i] = (bits[i] + 7) / 8 + (i != 0);
        if (bits[i] > hid->packet_size) return 0;
    }
    return !depth && inputs;
}

/* Standard GET_DESCRIPTOR reads only. Never change the configuration,
 * select an alternate setting, or detach a system driver. */
static int find_interface(PwUsbHid *hid, UsbApi *api, void *handle)
{
    uint8_t config[PW_USB_DESCRIPTOR_MAX];
    unsigned total, length = 0;
    int number = -1;

    if (api->control(handle, 0x80, 6, 0x0200, 0, config, 9, 200) != 9) return 0;
    total = le16(config + 2);
    if (total < 9 || total > sizeof(config) ||
        api->control(handle, 0x80, 6, 0x0200, 0, config, total, 200) != (int)total ||
        config[0] != 9 || config[1] != 2 || le16(config + 2) != total) return 0;
    for (unsigned i = 9; i < total;) {
        const uint8_t *p = config + i;
        if (total - i < 2 || p[0] < 2 || p[0] > total - i) return 0;
        i += p[0];
        if (p[1] == 4) {
            /* HID class, alternate zero, no boot keyboard or mouse. */
            number = p[0] >= 9 && !p[3] && p[5] == 3 && !p[6] && !p[7] ? p[2] : -1;
            length = 0;
        } else if (number >= 0 && p[1] == 0x21 && p[0] >= 9 && p[5] && p[6] == 0x22) {
            length = le16(p + 7);
        } else if (number >= 0 && p[1] == 5 && p[0] >= 7 && (p[2] & 0xf0) == 0x80 &&
                   (p[2] & 15) && (p[3] & 3) == 3 && length && length <= sizeof(hid->descriptor)) {
            hid->packet_size = le16(p + 4);
            if (!hid->packet_size || hid->packet_size > PW_USB_PACKET_MAX) continue;
            if (api->control(handle, 0x81, 6, 0x2200, number, hid->descriptor, length, 200) != (int)length)
                continue;
            hid->length = length;
            if (!reports(hid) || api->claim(handle, number)) continue;
            hid->interface_number = number;
            hid->endpoint = p[2];
            return 1;
        }
    }
    return 0;
}

int pw_usb_hid_open(PwUsbHid *hid, const char *selection)
{
    UsbApi api;
    void **devices = NULL;
    int count;

    memset(hid, 0, sizeof(*hid));
    if (!selection || strlen(selection) != 9 || selection[4] != ':' ||
        !hex4(selection, &hid->vid) || !hex4(selection + 5, &hid->pid) ||
        !load(&api, hid) || api.init()) return 0;
    count = api.list(&devices);
    for (int i = 0; devices && i < count; i++) {
        uint8_t d[18];
        void *handle = NULL;
        if (api.describe(devices[i], d) || d[0] != sizeof(d) || d[1] != 1 ||
            le16(d + 8) != hid->vid || le16(d + 10) != hid->pid || d[17] != 1) continue;
        if (api.open(devices[i], &handle) || !handle) continue;
        if (find_interface(hid, &api, handle)) {
            hid->version = le16(d + 12);
            hid->handle = handle;
            break;
        }
        hid->close(handle);
    }
    if (devices && count >= 0) api.unlist(devices, 1);
    if (!hid->handle) hid->exit();
    return hid->handle != NULL;
}

int pw_usb_hid_read(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX])
{
    int got = 0, size;
    int status = hid->interrupt(hid->handle, hid->endpoint, packet, hid->packet_size, &got, 100);
    if ((uint32_t)status == 0x80240007u) return 0; /* sceUsbd timeout */
    if (status) return -1;
    if (got <= 0 || got > hid->packet_size) return 0;
    size = hid->report_bytes[0] ? hid->report_bytes[0] : hid->report_bytes[packet[0]];
    return got >= size ? size : 0;
}

/* A 4 ms interrupt timeout lost alternate reports from a 20 Hz joystick
 * on hardware. Keep a longer read outstanding without holding the bus
 * lock or delaying pad input. Only the reader calls into the USB driver. */
enum { USB_QUEUE_SIZE = 32 };
struct PwUsbReader {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t space;
    int stop, failed;
    unsigned first, count;
    struct {
        unsigned length;
        uint8_t bytes[PW_USB_PACKET_MAX];
    } queue[USB_QUEUE_SIZE];
};

static void *read_reports(void *arg)
{
    PwUsbHid *hid = arg;
    struct PwUsbReader *r = hid->reader;
    uint8_t data[PW_USB_PACKET_MAX];

    pthread_mutex_lock(&r->lock);
    for (;;) {
        while (!r->stop && r->count == USB_QUEUE_SIZE)
            pthread_cond_wait(&r->space, &r->lock);
        if (r->stop) break;
        pthread_mutex_unlock(&r->lock);
        int n = pw_usb_hid_read(hid, data);
        pthread_mutex_lock(&r->lock);
        if (n < 0) {
            r->failed = 1;
            break;
        }
        if (!n) continue;
        unsigned next = (r->first + r->count) % USB_QUEUE_SIZE;
        memcpy(r->queue[next].bytes, data, n);
        r->queue[next].length = n;
        r->count++;
    }
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

static int start_reader(PwUsbHid *hid)
{
    struct PwUsbReader *r = calloc(1, sizeof(*r));
    if (!r) return -1;
    if (pthread_mutex_init(&r->lock, NULL)) goto fail;
    if (pthread_cond_init(&r->space, NULL)) goto destroy_lock;
    hid->reader = r;
    if (!pthread_create(&r->thread, NULL, read_reports, hid)) return 0;
    hid->reader = NULL;
    pthread_cond_destroy(&r->space);
destroy_lock:
    pthread_mutex_destroy(&r->lock);
fail:
    free(r);
    return -1;
}

int pw_usb_hid_poll(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX])
{
    struct PwUsbReader *r = hid->reader;
    if (!hid->handle) return -1;
    if (!r) return start_reader(hid);
    pthread_mutex_lock(&r->lock);
    int n = r->failed ? -1 : 0;
    if (r->count) {
        n = r->queue[r->first].length;
        memcpy(packet, r->queue[r->first].bytes, n);
        r->first = (r->first + 1) % USB_QUEUE_SIZE;
        if (r->count-- == USB_QUEUE_SIZE) pthread_cond_signal(&r->space);
    }
    pthread_mutex_unlock(&r->lock);
    return n;
}

static void stop_reader(PwUsbHid *hid)
{
    struct PwUsbReader *r = hid->reader;
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->stop = 1;
    pthread_cond_signal(&r->space);
    pthread_mutex_unlock(&r->lock);
    pthread_join(r->thread, NULL);
    pthread_cond_destroy(&r->space);
    pthread_mutex_destroy(&r->lock);
    free(r);
    hid->reader = NULL;
}

void pw_usb_hid_close(PwUsbHid *hid)
{
    if (!hid->handle) return;
    stop_reader(hid);
    hid->release(hid->handle, hid->interface_number);
    hid->close(hid->handle);
    hid->handle = NULL;
    hid->exit();
}
