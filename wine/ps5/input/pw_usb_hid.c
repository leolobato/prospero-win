/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_usb_hid.h"
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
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

static int load(UsbApi *api, PwUsbHid *hid, PwUsbSet *set)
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
    RESOLVE(hid->active, KernelDriverActive);
    RESOLVE(api->claim, ClaimInterface);
    RESOLVE(hid->interrupt, InterruptTransfer);
    RESOLVE(hid->release, ReleaseInterface);
    RESOLVE(hid->close, Close);
    RESOLVE(set->exit, Exit);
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
    uint32_t minimum = 0;
    int range = 0, control = 0, pointer = 0;
    uint16_t *bits = hid->report_bytes;

    memset(bits, 0, sizeof(hid->report_bytes));
    for (unsigned i = 0; i < hid->length;) {
        unsigned tag = hid->descriptor[i++], n = tag & 3;
        uint32_t v = 0;
        if (n == 3) n = 4;
        if (tag == 0xfe || n > hid->length - i) return 0;
        for (unsigned j = 0; j < n; j++) v |= (uint32_t)hid->descriptor[i++] << (8 * j);
        switch (tag & 0xfc) {
        case 0x04:
            if (v > 0xffff) return 0;
            page = v;
            break;
        case 0x08: case 0x18: case 0x28: {
            unsigned group = n == 4 ? v >> 16 : page;
            unsigned code = v & 0xffff;
            /* Explicitly allow controller controls. A gamepad application
             * can otherwise hide keys, consumer controls or system usages. */
            if (group == 1) {
                if (code != 1 && code != 4 && code != 5 &&
                    !(code >= 0x30 && code <= 0x3e) && !(code >= 0x90 && code <= 0x93)) return 0;
            } else if (group != 2 && group != 4 && group != 5 && group != 9) return 0;
            if (depth && group == 1 && code < 0x30) {
                if (code != 1) return 0;
                pointer = 1;
            } else control = 1;
            if (!depth) {
                if (usage || group != 1 || (tag & 0xfc) != 8 || (code != 4 && code != 5)) return 0;
                usage = code;
            }
            if ((tag & 0xfc) == 0x18) {
                if (range || (group == 1 && code < 0x30)) return 0;
                minimum = (group << 16) | code;
                range = 1;
            } else if ((tag & 0xfc) == 0x28) {
                if (!range || (minimum >> 16) != group || code < (minimum & 0xffff)) return 0;
                if (group == 1 && (minimum & 0xffff) <= 0x3e && code >= 0x90) return 0;
                range = 0;
            }
            break;
        }
        case 0xa0:
            if (!depth) {
                if (apps++ || v != 1 || !usage) return 0;
                hid->application = usage;
            } else if (v != 0 && v != 2) return 0;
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
        case 0x14: case 0x24: case 0x34: case 0x44: case 0x54: case 0x64:
        case 0x90: case 0xb0: break; /* globals, output and feature */
        default: return 0;
        case 0x80:
            if (pointer || (!(v & 1) && (!control || !(v & 2)))) return 0;
            if (!depth || !size || size > 32 || !count || count > PW_USB_PACKET_MAX * 8 ||
                bits[id] + size * count > PW_USB_PACKET_MAX * 8) return 0;
            bits[id] += size * count;
            inputs++;
            break;
        }
        if (!(tag & 0x0c)) {
            if (range) return 0;
            control = pointer = 0;
            usage = 0;
        } /* main items consume local usages */
    }
    for (unsigned i = 0; i < 256; i++) {
        if (!bits[i]) continue;
        bits[i] = (bits[i] + 7) / 8 + (i != 0);
        if (bits[i] > hid->packet_size) return 0;
    }
    return !depth && !range && inputs;
}

/* Standard GET_DESCRIPTOR reads only. Never change the configuration,
 * select an alternate setting, or detach a system driver. */
static int find_interface(PwUsbHid *hid, UsbApi *api, void *handle)
{
    uint8_t config[PW_USB_DESCRIPTOR_MAX];
    unsigned total, length = 0;
    int number = -1, found = 0;
    unsigned interfaces = 0, hid_count = 0;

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
            /* Preflight to the end before claiming. Reject a second HID
             * interface even if the first looked safe. */
            if (p[0] < 9 || p[3]) return 0;
            interfaces++;
            if (p[5] == 3 && (++hid_count > 1 || p[6] || p[7])) return 0;
            number = p[5] == 3 ? p[2] : -1;
            length = 0;
        } else if (number >= 0 && p[1] == 0x21 && p[0] >= 9 && p[5] && p[6] == 0x22) {
            length = le16(p + 7);
        } else if (!found && number >= 0 && p[1] == 5 && p[0] >= 7 && (p[2] & 0xf0) == 0x80 &&
                   (p[2] & 15) && (p[3] & 3) == 3 && length && length <= sizeof(hid->descriptor)) {
            hid->packet_size = le16(p + 4);
            if (!hid->packet_size || hid->packet_size > PW_USB_PACKET_MAX) continue;
            if (api->control(handle, 0x81, 6, 0x2200, number, hid->descriptor, length, 200) != (int)length)
                continue;
            hid->length = length;
            if (!reports(hid)) return 0;
            hid->interface_number = number;
            hid->endpoint = p[2];
            found = 1;
        }
    }
    return found && interfaces == config[4];
}

typedef struct { uint16_t vid, pid; } UsbId;
static int selection_ids(const char *s, UsbId ids[PW_USB_LIMIT])
{
    int count = 0;
    if (!s || !*s) return -1;
    if (!strcmp(s, "auto")) return 0;
    for (;;) {
        if (count == PW_USB_LIMIT || strlen(s) < 9 || s[4] != ':' ||
            !hex4(s, &ids[count].vid) || !hex4(s + 5, &ids[count].pid)) return -1;
        for (int j = 0; j < count; ++j)
            if (ids[j].vid == ids[count].vid && ids[j].pid == ids[count].pid) return -1;
        ++count;
        if (!s[9]) return count;
        if (s[9] != ',') return -1;
        s += 10;
    }
}

/* A stable opaque Windows instance discriminator. Never expose the serial
 * or use the hash to decide whether an interface may be opened. */
static uint64_t mix(uint64_t hash, const uint8_t *p, unsigned length)
{
    while (length--) hash = (hash ^ *p++) * UINT64_C(1099511628211);
    return hash;
}

static uint64_t serial_key(UsbApi *api, PwUsbHid *hid, uint8_t index)
{
    void *handle = hid->handle;
    uint8_t text[256];
    if (!index || api->control(handle, 0x80, 6, 0x0300, 0, text, 4, 100) != 4 ||
        text[1] != 3 || text[0] < 4) return 0;
    int n = api->control(handle, 0x80, 6, 0x0300 | index, le16(text + 2), text, 255, 100);
    if (n < 4 || n > 255 || (n & 1) || text[0] != n || text[1] != 3) return 0;
    uint8_t model[] = { hid->vid, hid->vid >> 8, hid->pid, hid->pid >> 8 };
    return mix(mix(UINT64_C(14695981039346656037), model, sizeof(model)), text + 2, n - 2);
}

void pw_usb_set_close(PwUsbSet *set)
{
    for (unsigned i = 0; i < set->count; i++) pw_usb_hid_close(&set->devices[i]);
    if (set->exit) set->exit();
    set->exit = NULL;
    set->count = 0;
}

typedef struct {
    void *dev;
    uint16_t vid, pid, version;
    uint8_t serial;
    int priority;
    unsigned order;
    uint64_t identity;
    int duplicate;
} Candidate;

static int earlier(const Candidate *a, const Candidate *b)
{
    if (a->priority != b->priority) return a->priority < b->priority;
    if (a->vid != b->vid) return a->vid < b->vid;
    if (a->pid != b->pid) return a->pid < b->pid;
    if (a->identity != b->identity) return a->identity < b->identity;
    return a->order < b->order;
}

/* KernelDriverActive is also 1 for an ordinary HID radio, so it is not a
 * pad identity. Without a selector, reserve driver-backed devices unless
 * known to be radios or lab fixtures. A device the player names is theirs.
 * Never detach a kernel driver. */
static int driver_exempt(const PwUsbHid *hid)
{
    if (hid->vid == 0x1209 && hid->pid == 0x4f54) return 1;
    return hid->vid == 0xcafe && (hid->pid == 0x4c10 || hid->pid == 0x4c15 || hid->pid == 0x4c20);
}

/* After the claim: an error, or a driver that was not there at the claim,
 * hands the device back to the system. */
static int reserved(PwUsbHid *hid, void *handle)
{
    int active = hid->active(handle, hid->interface_number);
    return active < 0 || active > 1 || active > hid->driver;
}

static int admit(PwUsbHid *hid, void *handle, int named)
{
    int active = hid->active(handle, hid->interface_number);
    if (active < 0 || active > 1 || (active && !named && !driver_exempt(hid))) return 0;
    hid->driver = (uint8_t)active;
    return 1;
}

unsigned pw_usb_hid_open_all(PwUsbSet *set, const char *selection, PwUsbSkip skip)
{
    UsbApi api = {0};
    PwUsbHid initial = {0};
    UsbId ids[PW_USB_LIMIT];
    void **devices = NULL;
    int filters = selection_ids(selection, ids);
    memset(set, 0, sizeof(*set));
    if (filters < 0) {
        if (selection && skip) skip(0, 0, "invalid selector");
        return 0;
    }
    if (!load(&api, &initial, set) || api.init()) {
        set->exit = NULL;
        if (skip) skip(0, 0, "USB unavailable");
        return 0;
    }
    int count = api.list(&devices);
    Candidate *list = devices && count > 0 && count <= 256 ? calloc(count, sizeof(*list)) : NULL;
    int used = 0;
    if (!list && skip) skip(0, 0, "empty or unavailable USB list");
    struct timespec start, now;
    int timed = !clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; list && i < count; ++i) {
        uint8_t d[18];
        if (api.describe(devices[i], d) || d[0] != sizeof(d) || d[1] != 1) continue;
        Candidate c = { devices[i], le16(d+8), le16(d+10), le16(d+12), d[16], 0, (unsigned)i, 0, 0 };
        while (c.priority < filters && (ids[c.priority].vid != c.vid || ids[c.priority].pid != c.pid))
            c.priority++;
        if (filters && c.priority == filters) continue;
        if (c.vid == 0x054c || d[17] != 1 || (d[4] && d[4] != 3 && d[4] != 239)) {
            if (skip) skip(c.vid, c.pid, c.vid == 0x054c ? "reserved for system" : "unsupported device");
            continue;
        }
        /* Sort twins before applying the device limit. Never retain a handle
         * across candidates or claim an interface just to read a serial. */
        if (c.serial) {
            if (timed && !clock_gettime(CLOCK_MONOTONIC, &now) && now.tv_sec - start.tv_sec >= 2) {
                if (skip) skip(c.vid, c.pid, "serial discovery time limit");
                continue;
            }
            initial.handle = NULL;
            if (api.open(c.dev, &initial.handle) || !initial.handle) {
                if (skip) skip(c.vid, c.pid, "open failed");
                continue;
            }
            initial.vid = c.vid;
            initial.pid = c.pid;
            c.identity = serial_key(&api, &initial, c.serial);
            initial.close(initial.handle);
            initial.handle = NULL;
        }
        int j = used++;
        while (j && earlier(&c, &list[j-1])) { list[j] = list[j-1]; j--; }
        list[j] = c;
    }
    /* Bound discovery across hubs as well as each descriptor request. */
    for (int i = 1; i < used; ++i) {
        Candidate *a = &list[i-1], *b = &list[i];
        if (a->vid == b->vid && a->pid == b->pid && a->identity == b->identity)
            a->duplicate = b->duplicate = 1;
    }
    for (int i = 0; i < used; ++i) {
        Candidate *c = &list[i];
        if (timed && !clock_gettime(CLOCK_MONOTONIC, &now) &&
            (now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec >= 3000000000LL) {
            if (skip) skip(c->vid, c->pid, "discovery time limit");
            break;
        }
        if (set->count == PW_USB_LIMIT) {
            if (skip) skip(c->vid, c->pid, "device limit");
            continue;
        }
        PwUsbHid *hid = &set->devices[set->count];
        *hid = initial;
        hid->vid = c->vid;
        hid->pid = c->pid;
        hid->version = c->version;
        void *handle = NULL;
        const char *reason = NULL;
        if (api.open(c->dev, &handle) || !handle) {
            if (skip) skip(c->vid, c->pid, "open failed");
            continue;
        }
        if (!find_interface(hid, &api, handle)) reason = "protected or unsupported layout";
        else if (!admit(hid, handle, filters > 0)) reason = "driver active or unknown";
        else if (api.claim(handle, hid->interface_number)) reason = "busy";
        if (reason) {
            if (skip) skip(c->vid, c->pid, reason);
            hid->close(handle);
            continue;
        }
        hid->handle = handle;
        hid->persistent = c->identity && !c->duplicate;
        hid->identity = hid->persistent ? c->identity : set->count + 1;
        set->count++;
    }
    free(list);
    if (devices && count >= 0) api.unlist(devices, 1);
    if (!set->count) pw_usb_set_close(set);
    return set->count;
}

int pw_usb_hid_read(PwUsbHid *hid, uint8_t packet[PW_USB_PACKET_MAX])
{
    int got = 0, size;
    int status = hid->interrupt(hid->handle, hid->endpoint, packet, hid->packet_size, &got, 100);
    if ((uint32_t)status == 0x80240007u) { hid->timeouts++; return 0; } /* sceUsbd timeout */
    if (status) return -1;
    if (got <= 0 || got > hid->packet_size) { hid->short_reads++; return 0; }
    size = hid->report_bytes[0] ? hid->report_bytes[0] : hid->report_bytes[packet[0]];
    if (!size) { hid->unknown_ids++; return 0; }
    if (got < size) { hid->short_reads++; return 0; }
    return size;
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

    struct timespec last = {0}, now;
    pthread_mutex_lock(&r->lock);
    for (;;) {
        if (r->count == USB_QUEUE_SIZE) hid->saturated++;
        while (!r->stop && r->count == USB_QUEUE_SIZE)
            pthread_cond_wait(&r->space, &r->lock);
        if (r->stop) break;
        pthread_mutex_unlock(&r->lock);
        /* Poll ownership on the reader, never on the controller bus. */
        int revoked = 0;
        if (!clock_gettime(CLOCK_MONOTONIC, &now) && now.tv_sec != last.tv_sec) {
            last = now;
            revoked = reserved(hid, hid->handle);
        }
        int n = revoked ? -1 : pw_usb_hid_read(hid, data);
        pthread_mutex_lock(&r->lock);
        if (n < 0) {
            if (revoked) {
                hid->revoked = 1;
                hid->dropped += r->count;
                r->count = 0;
            }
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
    hid->dropped += r->count;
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
}
