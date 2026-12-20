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

/* PlayStation 3 instruments in their legacy mode (12ba). The layout is a
 * gamepad followed by vendor-page pressure and motion fields, as a
 * PlayStation 3 pad's is, but the system does not read these as pads, so
 * their vendor fields are forwarded with the rest of the report. */
static int instrument(uint16_t vid, uint16_t pid)
{
    static const uint16_t pids[] = { 0x0100, 0x0120, 0x0140, 0x0200, 0x0210 };
    if (vid != 0x12ba) return 0;
    for (unsigned i = 0; i < sizeof(pids) / sizeof(*pids); i++)
        if (pids[i] == pid) return 1;
    return 0;
}

/* Leave axis/button interpretation to Wine. Check one Generic Desktop
 * joystick/gamepad application, and count input bits per ID so a padded
 * endpoint or a short transfer cannot overrun or truncate a HID report.
 * Decline layouts we cannot account for (long items, global push/pop).
 * NULL when the layout is accepted, else why it was not. */
static const char *reports(PwUsbHid *hid)
{
    uint32_t page = 0, usage = 0, size = 0, count = 0, id = 0;
    unsigned depth = 0, apps = 0, inputs = 0;
    uint32_t minimum = 0;
    int range = 0, control = 0, pointer = 0;
    int vendor = instrument(hid->vid, hid->pid);
    uint16_t *bits = hid->report_bytes;
    static const char malformed[] = "report descriptor: malformed or unsupported item";

    memset(bits, 0, sizeof(hid->report_bytes));
    for (unsigned i = 0; i < hid->length;) {
        unsigned tag = hid->descriptor[i++], n = tag & 3;
        uint32_t v = 0;
        if (n == 3) n = 4;
        if (tag == 0xfe || n > hid->length - i) return malformed;
        for (unsigned j = 0; j < n; j++) v |= (uint32_t)hid->descriptor[i++] << (8 * j);
        switch (tag & 0xfc) {
        case 0x04:
            if (v > 0xffff) return malformed;
            page = v;
            break;
        case 0x08: case 0x18: case 0x28: {
            unsigned group = n == 4 ? v >> 16 : page;
            unsigned code = v & 0xffff;
            /* Explicitly allow controller controls. A gamepad application
             * can otherwise hide keys, consumer controls or system usages. */
            if (group == 1) {
                if (code != 1 && code != 4 && code != 5 &&
                    !(code >= 0x30 && code <= 0x3e) && !(code >= 0x90 && code <= 0x93))
                    return code == 2 || code == 6 || code == 7 ?
                        "report descriptor: mouse or keyboard" : "report descriptor: non-controller usage";
            } else if (group >= 0xff00) {
                /* PlayStation-style pads carry vendor fields. */
                if (!vendor || group != 0xff00) return "report descriptor: vendor-defined fields";
            } else if (group != 2 && group != 4 && group != 5 && group != 9)
                return "report descriptor: non-controller usage";
            if (depth && group == 1 && code < 0x30) {
                if (code != 1) return "report descriptor: nested application";
                pointer = 1;
            } else control = 1;
            if (!depth) {
                if (usage || group != 1 || (tag & 0xfc) != 8 || (code != 4 && code != 5))
                    return "report descriptor: not a joystick or gamepad";
                usage = code;
            }
            if ((tag & 0xfc) == 0x18) {
                if (range || (group == 1 && code < 0x30)) return malformed;
                minimum = (group << 16) | code;
                range = 1;
            } else if ((tag & 0xfc) == 0x28) {
                if (!range || (minimum >> 16) != group || code < (minimum & 0xffff)) return malformed;
                if (group == 1 && (minimum & 0xffff) <= 0x3e && code >= 0x90) return malformed;
                range = 0;
            }
            break;
        }
        case 0xa0:
            if (!depth) {
                if (apps++) return "report descriptor: more than one application";
                if (v != 1 || !usage) return "report descriptor: not a joystick or gamepad";
                hid->application = usage;
            } else if (v != 0 && v != 2) return malformed;
            depth++;
            break;
        case 0xc0:
            if (!depth) return malformed;
            depth--;
            break;
        case 0x74: size = v; break;
        case 0x94: count = v; break;
        case 0x84:
            if (!v || v > 255 || bits[0]) return malformed;
            id = v;
            break;
        case 0x14: case 0x24: case 0x34: case 0x44: case 0x54: case 0x64:
        case 0x90: case 0xb0: break; /* globals, output and feature */
        default: return malformed;
        case 0x80:
            if (pointer) return "report descriptor: pointer collection";
            if (!(v & 1) && (!control || !(v & 2))) return "report descriptor: input without usage";
            if (!depth || !size || size > 32 || !count || count > PW_USB_PACKET_MAX * 8 ||
                bits[id] + size * count > PW_USB_PACKET_MAX * 8) return malformed;
            bits[id] += size * count;
            inputs++;
            break;
        }
        if (!(tag & 0x0c)) {
            if (range) return malformed;
            control = pointer = 0;
            usage = 0;
        } /* main items consume local usages */
    }
    for (unsigned i = 0; i < 256; i++) {
        if (!bits[i]) continue;
        bits[i] = (bits[i] + 7) / 8 + (i != 0);
        if (bits[i] > hid->packet_size) return "report larger than the endpoint packet";
    }
    if (depth || range) return malformed;
    return inputs ? NULL : "report descriptor: no input";
}

/* Standard GET_DESCRIPTOR and GET_PROTOCOL reads only. Never change the
 * configuration or protocol, select an alternate setting, or detach a
 * system driver. A boot subclass or protocol is allowed: reports() still
 * refuses a mouse or a keyboard, and some joysticks declare a boot mouse
 * interface. Such an interface must not be in the boot protocol, whose
 * reports do not follow the descriptor. A device with no HID interface
 * may instead have an Xbox 360 one (class ff/5d/01, the first of a wired
 * pad's vendor interfaces), which needs no descriptor: its reports have a
 * fixed layout. NULL when an interface was found, else why not. */
static const char *find_interface(PwUsbHid *hid, UsbApi *api, void *handle)
{
    uint8_t config[PW_USB_DESCRIPTOR_MAX];
    unsigned total, length = 0;
    int number = -1, found = 0, boot = 0;
    int xusb = -1, in_xusb = 0;
    uint8_t xin = 0, xout = 0, subtype = 0;
    unsigned xsize = 0;
    unsigned interfaces = 0, hid_count = 0;
    const char *why = NULL;
    static const char unreadable[] = "configuration descriptor unreadable";
    static const char malformed[] = "configuration descriptor malformed";

    if (api->control(handle, 0x80, 6, 0x0200, 0, config, 9, 200) != 9) return unreadable;
    total = le16(config + 2);
    if (total < 9 || total > sizeof(config) ||
        api->control(handle, 0x80, 6, 0x0200, 0, config, total, 200) != (int)total) return unreadable;
    if (config[0] != 9 || config[1] != 2 || le16(config + 2) != total) return malformed;
    for (unsigned i = 9; i < total;) {
        const uint8_t *p = config + i;
        if (total - i < 2 || p[0] < 2 || p[0] > total - i) return malformed;
        i += p[0];
        if (p[1] == 4) {
            /* Preflight to the end before claiming. Reject a second HID
             * interface even if the first looked safe. */
            if (p[0] < 9) return malformed;
            if (p[3]) return "alternate interface settings";
            interfaces++;
            if (p[5] == 3 && ++hid_count > 1) return "more than one HID interface";
            if (p[5] == 3 && (p[6] > 1 || p[7] > 2)) return "reserved HID subclass or protocol";
            number = p[5] == 3 ? p[2] : -1;
            boot = p[6];
            length = 0;
            in_xusb = xusb < 0 && p[5] == 0xff && p[6] == 0x5d && p[7] == 0x01;
            if (in_xusb) xusb = p[2];
        } else if (number >= 0 && p[1] == 0x21 && p[0] >= 9 && p[5] && p[6] == 0x22) {
            length = le16(p + 7);
        } else if (!found && number >= 0 && p[1] == 5 && p[0] >= 7 && (p[2] & 0xf0) == 0x80 &&
                   (p[2] & 15) && (p[3] & 3) == 3 && length && length <= sizeof(hid->descriptor)) {
            hid->packet_size = le16(p + 4);
            if (!hid->packet_size || hid->packet_size > PW_USB_PACKET_MAX) continue;
            if (api->control(handle, 0x81, 6, 0x2200, number, hid->descriptor, length, 200) != (int)length) {
                why = "report descriptor unreadable";
                continue;
            }
            hid->length = length;
            if ((why = reports(hid))) return why;
            /* A device that stalls the request is in the report protocol. */
            uint8_t protocol = 1;
            if (boot && api->control(handle, 0xa1, 3, 0, number, &protocol, 1, 200) == 1 && !protocol)
                return "boot protocol active";
            hid->interface_number = number;
            hid->endpoint = p[2];
            found = 1;
        } else if (in_xusb && p[1] == 0x21 && p[0] >= 5) {
            subtype = p[4]; /* the XInput subtype: 1 gamepad, 7 guitar, 8 drums... */
        } else if (in_xusb && p[1] == 5 && p[0] >= 7 && (p[2] & 15) && !(p[2] & 0x70) && (p[3] & 3) == 3) {
            if ((p[2] & 0x80) && !xin) {
                xin = p[2];
                xsize = le16(p + 4);
            } else if (!(p[2] & 0x80) && !xout && le16(p + 4) >= 8) {
                xout = p[2]; /* the rumble message is the longest output */
            }
        }
    }
    if (!found && !hid_count && xusb >= 0) {
        if (!xin || xsize < PW_USB_XUSB_REPORT || xsize > PW_USB_PACKET_MAX) return "no Xbox 360 input endpoint";
        if (interfaces != config[4]) return malformed;
        hid->xusb = 1;
        hid->subtype = subtype && subtype < 0x80 ? subtype : PW_USB_XUSB_GAMEPAD;
        hid->interface_number = xusb;
        hid->endpoint = xin;
        hid->out_endpoint = xout;
        hid->packet_size = xsize;
        hid->length = 0;
        memset(hid->report_bytes, 0, sizeof(hid->report_bytes));
        hid->report_bytes[0] = PW_USB_XUSB_REPORT;
        return NULL;
    }
    if (!found) return why ? why : hid_count ? "no HID input endpoint" : "no HID interface";
    return interfaces == config[4] ? NULL : malformed;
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

/* KernelDriverActive is 1 for every HID device the system has seen, a
 * plain radio included, so it cannot tell a pad from a joystick. Pads the
 * system reads are kept out by the Sony vendor ID, by reports(), which
 * refuses the vendor fields of PlayStation-style layouts (except on the
 * listed PlayStation 3 instruments), and by a claim the system refuses. Never detach a kernel driver. */
/* After the claim: an error, or a driver that was not there at the claim,
 * hands the device back to the system. */
static int reserved(PwUsbHid *hid, void *handle)
{
    int active = hid->active(handle, hid->interface_number);
    return active < 0 || active > 1 || active > hid->driver;
}

static int admit(PwUsbHid *hid, void *handle)
{
    int active = hid->active(handle, hid->interface_number);
    if (active < 0 || active > 1) return 0;
    hid->driver = (uint8_t)active;
    return 1;
}

unsigned pw_usb_hid_open_all(PwUsbSet *set, const char *selection, PwUsbSkip skip)
{
    return pw_usb_hid_open_with(set, selection, skip, PW_USB_LIMIT);
}

unsigned pw_usb_hid_open_with(PwUsbSet *set, const char *selection, PwUsbSkip skip, unsigned xusb_max)
{
    UsbApi api = {0};
    unsigned xusb = 0;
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
        if (c.vid == 0x054c || d[17] != 1 || (d[4] && d[4] != 3 && d[4] != 239 && d[4] != 0xff)) {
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
        reason = find_interface(hid, &api, handle);
        /* Before the claim, so the place goes to another device. */
        if (!reason && hid->xusb && xusb == xusb_max)
            reason = xusb_max ? "Xbox 360 controller limit" : "Xbox 360 controllers off";
        if (!reason && !admit(hid, handle)) reason = "driver state unknown";
        if (!reason && api.claim(handle, hid->interface_number)) reason = "busy";
        if (reason) {
            if (skip) skip(c->vid, c->pid, reason);
            hid->close(handle);
            continue;
        }
        hid->handle = handle;
        hid->persistent = c->identity && !c->duplicate;
        hid->identity = hid->persistent ? c->identity : set->count + 1;
        xusb += hid->xusb;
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
    /* An Xbox 360 interface also sends LED and rumble status messages. */
    if (hid->xusb) {
        if (!pw_usb_xusb_state(packet, got, NULL)) { hid->unknown_ids++; return 0; }
        return PW_USB_XUSB_REPORT;
    }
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
                __atomic_store_n(&hid->revoked, 1, __ATOMIC_RELEASE);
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

/* Xbox 360 output has a thread of its own: an interrupt OUT transfer can
 * wait for the device, and neither the reader's outstanding read nor the
 * bus thread may wait for it. Only the newest rumble is kept. A transfer the
 * device refuses is tried again a few times, unless a newer one replaces it:
 * a lost stop would leave the motors running. Nothing is sent once the
 * system has taken the device back. */
enum { USB_OUTPUT_TRIES = 8, USB_OUTPUT_RETRY_MS = 50 };

struct PwUsbWriter {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    int stop, led_pending, rumble_pending, led_tries, rumble_tries;
    uint8_t led, rumble[2], sent[2];
};

static int taken_back(PwUsbHid *hid)
{
    return __atomic_load_n(&hid->revoked, __ATOMIC_ACQUIRE) != 0;
}

static int send_output(PwUsbHid *hid, uint8_t *message, int length)
{
    int got = 0;
    if (taken_back(hid)) return 0;
    int status = hid->interrupt(hid->handle, hid->out_endpoint, message, length, &got, 100);
    if (status || got != length) {
        __atomic_add_fetch(&hid->unwritten, 1, __ATOMIC_RELAXED);
        return 0;
    }
    return 1;
}

static void *write_output(void *arg)
{
    PwUsbHid *hid = arg;
    struct PwUsbWriter *w = hid->writer;

    pthread_mutex_lock(&w->lock);
    for (;;) {
        while (!w->stop && !w->led_pending && !w->rumble_pending)
            pthread_cond_wait(&w->ready, &w->lock);
        if (w->stop) break;
        if (taken_back(hid)) {
            w->led_pending = w->rumble_pending = 0;
            continue;
        }
        uint8_t message[8] = {0};
        int length, rumble = !w->led_pending;
        if (rumble) {
            message[1] = length = 8;
            message[3] = w->rumble[0];
            message[4] = w->rumble[1];
            w->rumble_pending = 0;
        } else {
            message[0] = 1;
            message[1] = length = 3;
            message[2] = w->led;
            w->led_pending = 0;
        }
        pthread_mutex_unlock(&w->lock);
        int sent = send_output(hid, message, length);
        pthread_mutex_lock(&w->lock);
        if (sent) {
            if (rumble) memcpy(w->sent, message + 3, 2);
            continue;
        }
        /* Again, unless a newer one is waiting or the device is gone. */
        int *pending = rumble ? &w->rumble_pending : &w->led_pending;
        int *tries = rumble ? &w->rumble_tries : &w->led_tries;
        if (*pending || taken_back(hid) || ++*tries >= USB_OUTPUT_TRIES) continue;
        *pending = 1;
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += USB_OUTPUT_RETRY_MS * 1000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        while (!w->stop && pthread_cond_timedwait(&w->ready, &w->lock, &until) == 0) {
        }
    }
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

static struct PwUsbWriter *writer(PwUsbHid *hid)
{
    if (!hid->handle || !hid->xusb || !hid->out_endpoint || taken_back(hid)) return NULL;
    if (hid->writer) return hid->writer;
    struct PwUsbWriter *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    if (pthread_mutex_init(&w->lock, NULL)) goto fail;
    if (pthread_cond_init(&w->ready, NULL)) goto destroy_lock;
    hid->writer = w;
    if (!pthread_create(&w->thread, NULL, write_output, hid)) return w;
    hid->writer = NULL;
    pthread_cond_destroy(&w->ready);
destroy_lock:
    pthread_mutex_destroy(&w->lock);
fail:
    free(w);
    return NULL;
}

void pw_usb_xusb_rumble(PwUsbHid *hid, uint8_t left, uint8_t right)
{
    struct PwUsbWriter *w = writer(hid);
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    w->rumble[0] = left;
    w->rumble[1] = right;
    w->rumble_pending = 1;
    w->rumble_tries = 0;
    pthread_cond_signal(&w->ready);
    pthread_mutex_unlock(&w->lock);
}

void pw_usb_xusb_led(PwUsbHid *hid, uint8_t pattern)
{
    struct PwUsbWriter *w = writer(hid);
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    w->led = pattern;
    w->led_pending = 1;
    w->led_tries = 0;
    pthread_cond_signal(&w->ready);
    pthread_mutex_unlock(&w->lock);
}

/* After the reader: stop motors a game left running. */
static void stop_writer(PwUsbHid *hid)
{
    struct PwUsbWriter *w = hid->writer;
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    w->stop = 1;
    pthread_cond_signal(&w->ready);
    pthread_mutex_unlock(&w->lock);
    pthread_join(w->thread, NULL);
    if (!taken_back(hid) && (w->sent[0] || w->sent[1] || (w->rumble_pending && (w->rumble[0] || w->rumble[1])))) {
        uint8_t stop[8] = { 0, 8 };
        send_output(hid, stop, sizeof(stop));
    }
    pthread_cond_destroy(&w->ready);
    pthread_mutex_destroy(&w->lock);
    free(w);
    hid->writer = NULL;
}

int pw_usb_xusb_state(const uint8_t *report, int length, PwUsbXusbState *state)
{
    if (length < PW_USB_XUSB_REPORT || report[0] || report[1] != PW_USB_XUSB_REPORT) return 0;
    if (!state) return 1;
    state->buttons = le16(report + 2) & 0xf7ff; /* 0x0800 is no button */
    state->left_trigger = report[4];
    state->right_trigger = report[5];
    state->thumb_lx = (int16_t)le16(report + 6);
    state->thumb_ly = (int16_t)le16(report + 8);
    state->thumb_rx = (int16_t)le16(report + 10);
    state->thumb_ry = (int16_t)le16(report + 12);
    return 1;
}

void pw_usb_hid_close(PwUsbHid *hid)
{
    if (!hid->handle) return;
    stop_reader(hid);
    stop_writer(hid);
    hid->release(hid->handle, hid->interface_number);
    hid->close(hid->handle);
    hid->handle = NULL;
}
