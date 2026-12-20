/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "../wine/ps5/input/pw_usb_hid.h"
#include <assert.h>
#include <sched.h>
#include <stdatomic.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

/* A joystick with 24 buttons followed by eight 16-bit axes, like the
 * classic radio report. No report ID: button 1 is bit 0 of byte 0. */
static const uint8_t radio[] = {
    5,1, 9,5, 0xa1,1, 0xa1,0, 5,9, 0x19,1, 0x29,24, 0x15,0, 0x25,1, 0x95,24, 0x75,1, 0x81,2,
    5,1, 9,0x30, 9,0x31, 9,0x32, 9,0x33, 9,0x34, 9,0x35, 9,0x36, 9,0x37,
    0x16,0,0, 0x26,0xff,7, 0x75,16, 0x95,8, 0x81,2, 0xc0, 0xc0
};
static const uint8_t numbered[] = {
    5,1, 9,4, 0xa1,1, 0x85,7, 9,0x30, 0x75,8, 0x95,1, 0x81,2, 0xc0
};
static uint8_t config[] = {
    9,2, 59,0, 2,1,0,0x80,50,
    9,4,0,0,1,1,0,0,0, 9,0x21,0x11,1,0,1,0x22,59,0, 7,5,0x81,3,8,0,4,
    9,4,1,0,1,3,0,0,0, 9,0x21,0x11,1,0,1,0x22,sizeof(radio),0, 7,5,0x82,3,32,0,4
};
static uint8_t descriptor[256], packet[32];
static int modules, inits, exits, opens, closes, claims, releases, lists, busy, got, status;
static int internal_only, internal_lookups;
static int device, other, more[5], total = 2, reserved, fail_first, serials;
static atomic_int owned;
/* Another device's descriptors, for tests that replace the radio's. */
static const uint8_t *cfg = config;
static unsigned cfg_size = sizeof(config), report_size, iface = 1, ep = 0x82, mps = 32;
static uint16_t device_vid, device_pid;
static uint8_t device_class;
static int protocol = 1, protocols;
static int active(void *h, int i) { assert(h && i == (int)iface); return atomic_load(&owned); }
static PwUsbSet set;
static int single(PwUsbHid *hid, const char *selection)
{
    assert(!set.count);
    if (!pw_usb_hid_open_all(&set, selection, NULL)) return 0;
    assert(set.count == 1);
    *hid = set.devices[0];
    set.devices[0].handle = NULL;
    return 1;
}
static void close_single(PwUsbHid *hid)
{
    pw_usb_hid_close(hid);
    pw_usb_set_close(&set);
}
static void *devices[] = { &other, &device, more, more+1, more+2, more+3, more+4, NULL };

static void setup(const uint8_t *data, size_t size)
{
    memcpy(descriptor, data, size);
    config[50] = (uint8_t)size;
}
static int init(void) { inits++; return 0; }
static void finish(void) { exits++; }
static int list(void ***out) { *out = devices; lists++; return total; }
static void unlist(void **l, int unref) { assert(l == devices && unref); lists--; }
static int describe(void *dev, void *out)
{
    uint8_t d[18] = { 18,1,0,2,0,0,0,64,9,0x12,0x54,0x4f,1,2,0,0,0,1 };
    if (dev == &other) d[8] = 8;
    if (dev == &device && device_vid) {
        d[8] = device_vid; d[9] = device_vid >> 8; d[10] = device_pid; d[11] = device_pid >> 8;
    }
    if (dev == &device) d[4] = d[5] = d[6] = device_class;
    if (reserved && dev == &other) { d[8] = 0x4c; d[9] = 5; }
    d[16] = serials;
    memcpy(out, d, sizeof(d));
    return 0;
}
static int open_device(void *dev, void **h) { if (fail_first && dev == &other) return -1; *h = dev; opens++; return 0; }
static void close_device(void *h) { assert(h != NULL); closes++; }
static int claim(void *h, int i) { assert(h != NULL && i == (int)iface); claims++; return busy; }
static int release(void *h, int i) { assert(h != NULL && i == (int)iface); releases++; return 0; }
static int control(void *h, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   uint8_t *data, uint16_t size, unsigned timeout)
{
    assert(h != NULL && timeout);
    if (request == 3) { /* GET_PROTOCOL, only on a boot interface */
        assert(type == 0xa1 && !value && index == iface && size == 1 && cfg != config);
        protocols++;
        if (protocol < 0) return -1;
        data[0] = (uint8_t)protocol;
        return 1;
    }
    assert(request == 6);
    if (value == 0x0300) { memcpy(data, (uint8_t[]){4,3,9,4}, 4); return 4; }
    if (value >= 0x0301 && value <= 0x0303) {
        int key = serials == 1 && h == &device ? 65 : 66;
        if (serials == 3) key = h == &device ? 65 : 66 + ((int *)h - more);
        memcpy(data, (uint8_t[]){4,3,key,0}, 4);
        return 4;
    }
    if (type == 0x80 && value == 0x0200 && !index) {
        assert(size == 9 || size == cfg_size);
        memcpy(data, cfg, size);
    } else if (cfg != config) {
        assert(type == 0x81 && value == 0x2200 && index == iface && size == report_size);
        memcpy(data, descriptor, size);
    } else {
        /* A boot HID interface 0 is read too before the second HID interface refuses both. */
        assert(type == 0x81 && value == 0x2200 && index <= 1 && size == (index == config[11] ? config[25] : config[50]));
        memcpy(data, descriptor, size);
    }
    return size;
}
static int interrupt(void *h, uint8_t endpoint, uint8_t *data, int size, int *count, unsigned timeout)
{
    assert(h != NULL && endpoint == ep && size == (int)mps && timeout > 50 && timeout <= 150);
    memcpy(data, packet, sizeof(packet));
    *count = got;
    return status;
}
int sceSysmoduleGetModuleHandleInternal(uint32_t id, int32_t *module)
{
    modules++;
    if (id == 0xb7 && internal_only) return -1;
    if (id == 0x800000b7u) internal_lookups++;
    assert(id == (internal_only ? 0x800000b7u : 0xb7));
    *module = 42;
    return 0;
}
int sceKernelDlsym(int32_t module, const char *name, void **address)
{
    assert(module == 42);
#define SYMBOL(s, f) if (!strcmp(name, "sceUsbd" #s)) { *address = (void *)f; return 0; }
    SYMBOL(KernelDriverActive, active)
    SYMBOL(Init, init)
    SYMBOL(Exit, finish)
    SYMBOL(GetDeviceList, list)
    SYMBOL(FreeDeviceList, unlist)
    SYMBOL(GetDeviceDescriptor, describe)
    SYMBOL(Open, open_device)
    SYMBOL(Close, close_device)
    SYMBOL(ClaimInterface, claim)
    SYMBOL(ReleaseInterface, release)
    SYMBOL(ControlTransfer, control)
    SYMBOL(InterruptTransfer, interrupt)
#undef SYMBOL
    return -1;
}

static pthread_t bus_thread;
static atomic_int produced;
static int burst(void *h, uint8_t ep, uint8_t *data, int size, int *count, unsigned timeout)
{
    assert(!pthread_equal(bus_thread, pthread_self()));
    assert(h != NULL && ep == 0x82 && size == 32 && timeout > 50 && timeout <= 150);
    int n = atomic_fetch_add(&produced, 1);
    if (!n) return (int)0x80240007u; /* idle before the first report */
    if (n > 415) return (int)0x80240004u; /* unplug with reports queued */
    memset(data, 0, 19);
    data[0] = n;
    data[1] = n >> 8;
    *count = 19;
    return 0;
}

static atomic_int entered, resume, finished, closing;

static int gated_read(void *h, uint8_t ep, uint8_t *data, int size, int *count, unsigned timeout)
{
    assert(h != NULL && ep == 0x82 && data && size == 32 && timeout);
    atomic_store(&entered, 1);
    while (!atomic_load(&resume)) sched_yield();
    *count = 0;
    atomic_store(&finished, 1);
    return (int)0x80240004u;
}

static int checked_release(void *h, int i)
{
    assert(atomic_load(&finished));
    return release(h, i);
}

static void *close_during_read(void *arg)
{
    atomic_store(&closing, 1);
    close_single(arg);
    return NULL;
}

static void test_reader(void)
{
    PwUsbHid hid;
    uint8_t buf[PW_USB_PACKET_MAX];
    alarm(10); /* Bound blocked poll, full-queue and join regressions. */
    bus_thread = pthread_self();
    setup(radio, sizeof(radio));
    for (int run = 0; run < 2; run++) {
        atomic_store(&produced, 0);
        assert(single(&hid, "1209:4F54"));
        hid.interrupt = burst;
        assert(!pw_usb_hid_poll(&hid, buf));
        while (atomic_load(&produced) < 33) {
            sched_yield();
        }
        if (!run) {
            int received = 0;
            for (;;) {
                int n = pw_usb_hid_poll(&hid, buf);
                if (n < 0) break;
                if (!n) { sched_yield(); continue; }
                received++;
                assert(n == 19 && (buf[0] | (buf[1] << 8)) == received);
            }
            assert(received == 415);
        }
        /* The second run stops with a full queue and no consumer. */
        close_single(&hid);
        assert(!hid.reader && pw_usb_hid_poll(&hid, buf) < 0);
    }
    pthread_t closer;
    assert(single(&hid, "1209:4F54"));
    hid.interrupt = gated_read;
    hid.release = checked_release;
    assert(!pw_usb_hid_poll(&hid, buf));
    while (!atomic_load(&entered)) sched_yield();
    assert(!pw_usb_hid_poll(&hid, buf)); /* No wait for the in-flight transfer. */
    assert(!pthread_create(&closer, NULL, close_during_read, &hid));
    while (!atomic_load(&closing)) sched_yield();
    atomic_store(&resume, 1);
    assert(!pthread_join(closer, NULL));
    assert(!lists && inits == exits && opens == closes && releases == 5);
    alarm(0);
}

static void test_set(void)
{
    const char *invalid[] = { NULL, "", "AUTO", "auto,", "1209:4f54,", "1209:4F54,1209:4f54",
                              "0001:0001,0002:0002,0003:0003,0004:0004,0005:0005" };
    int before = modules;
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i)
        assert(!pw_usb_hid_open_all(&set, invalid[i], NULL));
    assert(modules == before);
    setup(radio, sizeof(radio));
    assert(pw_usb_hid_open_all(&set, "1209:4f54,1208:4f54,0000:0001,0000:0002", NULL) == 2);
    assert(set.devices[0].handle == &device && set.devices[1].handle == &other);
    pw_usb_set_close(&set);
    total = 7;
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 4);
    assert(set.devices[0].handle == &other);
    for (int i = 0; i < 4; i++)
        assert(!set.devices[i].persistent && set.devices[i].identity == (unsigned)i + 1);
    pw_usb_set_close(&set);
    total = 3;
    serials = 1;
    assert(pw_usb_hid_open_all(&set, "1209:4F54", NULL) == 2);
    uint64_t first = set.devices[0].identity;
    assert(set.devices[0].persistent && set.devices[1].persistent && first < set.devices[1].identity);
    pw_usb_set_close(&set);
    devices[1] = more;
    devices[2] = &device;
    assert(pw_usb_hid_open_all(&set, "1209:4F54", NULL) == 2 && first == set.devices[0].identity);
    pw_usb_set_close(&set);
    devices[1] = &device;
    devices[2] = more;
    serials = 2;
    assert(pw_usb_hid_open_all(&set, "1209:4F54", NULL) == 2);
    assert(!set.devices[0].persistent && !set.devices[1].persistent &&
           set.devices[0].identity != set.devices[1].identity);
    pw_usb_set_close(&set);
    total = 6;
    serials = 3;
    assert(pw_usb_hid_open_all(&set, "1209:4F54", NULL) == 4);
    uint64_t keys[4];
    for (int i = 0; i < 4; ++i) keys[i] = set.devices[i].identity;
    pw_usb_set_close(&set);
    devices[1] = more + 3;
    devices[5] = &device;
    assert(pw_usb_hid_open_all(&set, "1209:4F54", NULL) == 4);
    for (int i = 0; i < 4; ++i) assert(keys[i] == set.devices[i].identity);
    pw_usb_set_close(&set);
    devices[1] = &device;
    devices[5] = more + 3;
    serials = 0;
    total = 2;
    fail_first = 1;
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 1 && set.devices[0].handle == &device);
    pw_usb_set_close(&set);
    fail_first = 0;
    reserved = 1;
    before = opens;
    assert(!pw_usb_hid_open_all(&set, "054C:4F54", NULL) && before == opens);
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 1 && opens == before + 1);
    pw_usb_set_close(&set);
    reserved = 0;
    atomic_store(&owned, 1);
    /* The system reports a driver on every HID device it has seen, so a
     * driver alone skips nothing, named or automatic. */
    assert(pw_usb_hid_open_all(&set, "1208:4F54", NULL) == 1 && set.devices[0].handle == &other &&
           set.devices[0].driver == 1);
    pw_usb_set_close(&set);
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 2);
    pw_usb_set_close(&set);
    descriptor[3] = 4;
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 2);
    pw_usb_set_close(&set);
    /* A PlayStation-style layout, as licensed pads copy it, carries vendor
     * fields: never opened, so the pad is not read twice. */
    const uint8_t ds4[] = {5,1,9,5,0xa1,1,0x85,1,9,0x30,9,0x31,9,0x32,9,0x35,0x15,0,0x26,0xff,0,0x75,8,0x95,4,
                           0x81,2,9,0x39,0x15,0,0x25,7,0x35,0,0x46,0x3b,1,0x65,0x14,0x75,4,0x95,1,0x81,0x42,
                           0x65,0,5,9,0x19,1,0x29,14,0x15,0,0x25,1,0x75,1,0x95,14,0x81,2,
                           6,0,0xff,9,0x20,0x75,6,0x95,1,0x15,0,0x25,0x7f,0x81,2,0xc0};
    uint8_t kept[sizeof(radio)];
    memcpy(kept, descriptor, sizeof(kept));
    setup(ds4, sizeof(ds4));
    assert(!pw_usb_hid_open_all(&set, "auto", NULL) && !pw_usb_hid_open_all(&set, "1208:4F54", NULL));
    setup(ds4, sizeof(ds4) - 16);
    descriptor[sizeof(ds4) - 16] = 0xc0;
    config[50] = (uint8_t)(sizeof(ds4) - 15);
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 2);
    pw_usb_set_close(&set);
    setup(kept, sizeof(radio));
    descriptor[3] = 4;
    atomic_store(&owned, 2);
    assert(!pw_usb_hid_open_all(&set, "1208:4F54", NULL) && !pw_usb_hid_open_all(&set, "auto", NULL));
    atomic_store(&owned, -1);
    assert(!pw_usb_hid_open_all(&set, "1208:4F54", NULL) && !pw_usb_hid_open_all(&set, "auto", NULL));
    atomic_store(&owned, 0);

    before = claims;
    config[14] = 3;
    config[15] = 1;
    assert(!pw_usb_hid_open_all(&set, "auto", NULL));
    uint8_t saved[sizeof(config)];
    memcpy(saved, config, sizeof(saved));
    memcpy(config+9, saved+34, 25);
    memcpy(config+34, saved+9, 25);
    assert(!pw_usb_hid_open_all(&set, "auto", NULL));
    memcpy(config, saved, sizeof(config));
    config[14] = 1;
    config[15] = 0;
    for (int page = 7; page <= 12; page += 5) {
        descriptor[9] = page;
        assert(!pw_usb_hid_open_all(&set, "auto", NULL));
    }
    const uint8_t qualified[] = {5,1,9,5,0xa1,1,0x0b,4,0,7,0,0x75,8,0x95,1,0x81,2,0xc0};
    setup(qualified, sizeof(qualified));
    assert(!pw_usb_hid_open_all(&set, "auto", NULL));
    const uint8_t axes[] = {5,1,9,5,0xa1,1,0x19,0x30,0x29,0x90,0x75,8,0x95,2,0x81,2,0xc0};
    setup(axes, sizeof(axes));
    assert(!pw_usb_hid_open_all(&set, "auto", NULL) && claims == before);
    descriptor[9] = 0x31;
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 2);
    pw_usb_set_close(&set);

    alarm(10);
    setup(radio, sizeof(radio));
    assert(pw_usb_hid_open_all(&set, "auto", NULL) == 2);
    uint8_t buf[PW_USB_PACKET_MAX];
    atomic_store(&produced, 0);
    set.devices[1].interrupt = burst;
    assert(!pw_usb_hid_poll(&set.devices[1], buf));
    while (atomic_load(&produced) < 33) sched_yield();
    atomic_store(&owned, 1);
    assert(!pw_usb_hid_poll(&set.devices[0], buf));
    while (!pw_usb_hid_poll(&set.devices[0], buf)) sched_yield();
    pw_usb_hid_close(&set.devices[0]);
    assert(set.devices[0].revoked && inits == exits + 1);
    int received = 0;
    for (;;) {
        int n = pw_usb_hid_poll(&set.devices[1], buf);
        if (n < 0) break;
        if (!n) { sched_yield(); continue; }
        ++received;
        assert(n == 19 && (buf[0] | (buf[1] << 8)) == received);
    }
    assert(received == 415);
    pw_usb_set_close(&set);
    pw_usb_set_close(&set);
    assert(!lists && inits == exits && opens == closes);
    alarm(0);
}

static unsigned skips;
static uint16_t skipped_vid, skipped_pid;
static const char *skipped;
static void record_skip(uint16_t vid, uint16_t pid, const char *reason)
{
    assert(reason && *reason);
    skips++;
    skipped_vid = vid;
    skipped_pid = pid;
    skipped = reason;
}

static void use(const uint8_t *configuration, unsigned size, const uint8_t *report, unsigned length,
                uint16_t vid, uint16_t pid)
{
    cfg = configuration;
    cfg_size = size;
    report_size = length;
    if (length) memcpy(descriptor, report, length);
    device_vid = vid;
    device_pid = pid;
}

/* Devices reported on leolobato/playden-ps5#32, with their own descriptors. */
static void test_reported(void)
{
    /* DJI FPV Remote Controller 3: a gamepad report on a HID interface
     * that declares a boot mouse (subclass 1, protocol 2), behind two
     * vendor interfaces. */
    static const uint8_t rc3_config[] = {
        0x09,0x02,0x4a,0x00,0x03,0x01,0x00,0xc0,0xfa, 0x08,0x0b,0x00,0x02,0xff,0x43,0x01,0x05,
        0x09,0x04,0x00,0x00,0x02,0xff,0x43,0x01,0x05, 0x07,0x05,0x01,0x02,0x40,0x00,0x00,
        0x07,0x05,0x81,0x02,0x40,0x00,0x00, 0x09,0x04,0x01,0x00,0x00,0xff,0x43,0x01,0x05,
        0x09,0x04,0x02,0x00,0x01,0x03,0x01,0x02,0x06, 0x09,0x21,0x11,0x01,0x00,0x01,0x22,0x32,0x00,
        0x07,0x05,0x82,0x03,0x40,0x00,0x02 };
    static const uint8_t rc3[] = {
        0x05,0x01,0x09,0x05,0xa1,0x01,0xa1,0x00,0x05,0x09,0x19,0x01,0x29,0x18,0x15,0x00,0x25,0x01,
        0x95,0x18,0x75,0x01,0x81,0x02,0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x32,0x09,0x33,0x09,0x34,
        0x16,0x6c,0xfd,0x26,0x94,0x02,0x75,0x10,0x95,0x05,0x81,0x02,0xc0,0xc0 };
    /* A real boot mouse on the same interface stays the system's. */
    static const uint8_t mouse[] = {
        0x05,0x01,0x09,0x02,0xa1,0x01,0x09,0x01,0xa1,0x00,0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,
        0x25,0x01,0x95,0x03,0x75,0x01,0x81,0x02,0x95,0x01,0x75,0x05,0x81,0x01,0x05,0x01,0x09,0x30,
        0x09,0x31,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x02,0x81,0x06,0xc0,0xc0 };
    /* Stage Tour guitar in its legacy PlayStation 3 mode (12ba:0100), from
     * its USB Studio capture: 13 buttons, a hat and four axes, then twelve
     * pressure bytes and four motion axes on the vendor page. The capture
     * has no configuration descriptor: one HID interface, like the radio's. */
    static const uint8_t guitar[] = {
        0x05,0x01,0x09,0x05,0xa1,0x01,0x15,0x00,0x25,0x01,0x35,0x00,0x45,0x01,0x75,0x01,
        0x95,0x0d,0x05,0x09,0x19,0x01,0x29,0x0d,0x81,0x02,0x95,0x03,0x81,0x01,0x05,0x01,
        0x25,0x07,0x46,0x3b,0x01,0x75,0x04,0x95,0x01,0x65,0x14,0x09,0x39,0x81,0x42,0x65,
        0x00,0x95,0x01,0x81,0x01,0x26,0xff,0x00,0x46,0xff,0x00,0x09,0x30,0x09,0x31,0x09,
        0x32,0x09,0x35,0x75,0x08,0x95,0x04,0x81,0x02,0x06,0x00,0xff,0x09,0x20,0x09,0x21,
        0x09,0x22,0x09,0x23,0x09,0x24,0x09,0x25,0x09,0x26,0x09,0x27,0x09,0x28,0x09,0x29,
        0x09,0x2a,0x09,0x2b,0x95,0x0c,0x81,0x02,0x0a,0x21,0x26,0x95,0x08,0xb1,0x02,0x0a,
        0x21,0x26,0x91,0x02,0x26,0xff,0x03,0x46,0xff,0x03,0x09,0x2c,0x09,0x2d,0x09,0x2e,
        0x09,0x2f,0x75,0x10,0x95,0x04,0x81,0x02,0xc0 };
    static const uint8_t guitar_config[] = {
        9,2, 41,0, 1,1,0,0x80,50,
        9,4,0,0,2,3,0,0,0, 9,0x21,0x11,1,0,1,0x22,sizeof(guitar),0, 7,5,0x81,3,64,0,10,
        7,5,0x02,3,64,0,10 };
    /* The capture's first report: no buttons, hat released, sticks centred. */
    static const uint8_t strum[27] = { 0,0,0x0f,0x80,0x80,0xea,0x80,0 };
    PwUsbHid hid;
    uint8_t buf[PW_USB_PACKET_MAX];
    int before = claims;

    assert(sizeof(rc3_config) == 0x4a && sizeof(rc3) == 0x32 && sizeof(guitar) == 137);
    use(rc3_config, sizeof(rc3_config), rc3, sizeof(rc3), 0x2ca3, 0x1021);
    iface = 2;
    assert(pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) == 1 && !skips);
    assert(set.devices[0].interface_number == 2 && set.devices[0].endpoint == 0x82 &&
           set.devices[0].packet_size == 64 && set.devices[0].report_bytes[0] == 13 &&
           set.devices[0].application == 5 && claims == before + 1);
    pw_usb_set_close(&set);
    assert(protocols == 1);
    protocol = -1; /* a stall leaves the report protocol */
    assert(pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) == 1 && !skips && protocols == 2);
    pw_usb_set_close(&set);
    protocol = 0; /* boot reports would not follow the descriptor */
    assert(!pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) && skips == 1 &&
           !strcmp(skipped, "boot protocol active"));
    protocol = 1;
    uint8_t odd[sizeof(rc3_config)];
    memcpy(odd, rc3_config, sizeof(odd));
    odd[56] = 0xff; /* reserved protocol */
    use(odd, sizeof(odd), rc3, sizeof(rc3), 0x2ca3, 0x1021);
    assert(!pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) && skips == 2 &&
           !strcmp(skipped, "reserved HID subclass or protocol"));
    odd[56] = 2;
    odd[55] = 2; /* reserved subclass */
    assert(!pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) && skips == 3);
    before = claims;
    skips = 0;
    use(rc3_config, sizeof(rc3_config), mouse, sizeof(mouse), 0x2ca3, 0x1021);
    assert(!pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) && claims == before);
    assert(skips == 1 && skipped_vid == 0x2ca3 && skipped_pid == 0x1021 &&
           !strcmp(skipped, "report descriptor: mouse or keyboard"));
    /* A boot keyboard with a keyboard descriptor, as the system reads it. */
    static const uint8_t keyboard[] = {
        0x05,0x01,0x09,0x06,0xa1,0x01,0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
        0x75,0x01,0x95,0x08,0x81,0x02,0x95,0x06,0x75,0x08,0x26,0xff,0x00,0x19,0x00,0x29,0xff,
        0x81,0x00,0xc0 };
    memcpy(odd, rc3_config, sizeof(odd));
    odd[56] = 1;
    odd[65] = sizeof(keyboard);
    use(odd, sizeof(odd), keyboard, sizeof(keyboard), 0x2ca3, 0x1021);
    assert(!pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) && claims == before && skips == 2 &&
           !strcmp(skipped, "report descriptor: mouse or keyboard"));
    skips = 1;

    use(guitar_config, sizeof(guitar_config), guitar, sizeof(guitar), 0x12ba, 0x0100);
    iface = 0;
    ep = 0x81;
    mps = 64;
    assert(single(&hid, "12BA:0100"));
    assert(hid.report_bytes[0] == 27 && hid.packet_size == 64 && hid.endpoint == 0x81);
    memcpy(packet, strum, sizeof(strum));
    got = 27;
    status = 0;
    assert(pw_usb_hid_read(&hid, buf) == 27 && !memcmp(buf, strum, sizeof(strum)));
    got = 26;
    assert(!pw_usb_hid_read(&hid, buf));
    got = 64; /* endpoint padding */
    assert(pw_usb_hid_read(&hid, buf) == 27);
    close_single(&hid);
    for (unsigned i = 0; i < 4; i++) {
        static const uint16_t pids[] = { 0x0120, 0x0140, 0x0200, 0x0210 };
        use(guitar_config, sizeof(guitar_config), guitar, sizeof(guitar), 0x12ba, pids[i]);
        char id[10];
        snprintf(id, sizeof(id), "12BA:%04X", pids[i]);
        assert(pw_usb_hid_open_all(&set, id, record_skip) == 1);
        pw_usb_set_close(&set);
    }
    /* Only the instruments' own vendor page. */
    uint8_t other_page[sizeof(guitar)];
    memcpy(other_page, guitar, sizeof(other_page));
    assert(other_page[73] == 6 && other_page[74] == 0 && other_page[75] == 0xff);
    other_page[74] = 1;
    use(guitar_config, sizeof(guitar_config), other_page, sizeof(other_page), 0x12ba, 0x0100);
    assert(!pw_usb_hid_open_all(&set, "12BA:0100", record_skip) && skips == 2 &&
           !strcmp(skipped, "report descriptor: vendor-defined fields"));
    skips = 1;
    /* The same layout from anything else is a PlayStation-style pad. */
    before = claims;
    use(guitar_config, sizeof(guitar_config), guitar, sizeof(guitar), 0x1209, 0x0100);
    assert(!pw_usb_hid_open_all(&set, "1209:0100", record_skip) && claims == before);
    assert(skips == 2 && skipped_vid == 0x1209 && skipped_pid == 0x0100 && !strcmp(skipped, "report descriptor: vendor-defined fields"));
    use(guitar_config, sizeof(guitar_config), guitar, sizeof(guitar), 0x12ba, 0x0101);
    assert(!pw_usb_hid_open_all(&set, "12BA:0101", record_skip) && claims == before && skips == 3);
    /* A device with no HID interface says so. */
    uint8_t cut[49]; /* the two vendor interfaces only */
    memcpy(cut, rc3_config, sizeof(cut));
    cut[2] = sizeof(cut);
    cut[4] = 2;
    use(cut, sizeof(cut), rc3, sizeof(rc3), 0x2ca3, 0x1021);
    assert(!pw_usb_hid_open_all(&set, "2CA3:1021", record_skip) && skips == 4 &&
           !strcmp(skipped, "no HID interface"));
    assert(!lists && inits == exits && opens == closes);
}

/* Output an Xbox 360 interface sent, in order. */
static uint8_t sent[32][8];
static atomic_int sends;
static atomic_int out_status;
static int xusb_transfer(void *h, uint8_t endpoint, uint8_t *data, int size, int *count, unsigned timeout)
{
    if (endpoint & 0x80) return interrupt(h, endpoint, data, size, count, timeout);
    /* The result is settled before the send is counted, so a test that
     * waits for the count and then changes it never changes this one. */
    int result = atomic_load(&out_status);
    int n = atomic_load(&sends);
    assert(h != NULL && endpoint == 0x02 && (size == 8 || size == 3) && timeout > 50 && timeout <= 150 && n < 32);
    memset(sent[n], 0, sizeof(sent[n]));
    memcpy(sent[n], data, size);
    *count = result ? 0 : size;
    atomic_store(&sends, n + 1);
    return result;
}
static void wait_sends(int n)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (atomic_load(&sends) < n) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        assert(now.tv_sec - start.tv_sec < 5);
        sched_yield();
    }
}
static void settle(void)
{
    struct timespec pause = { 0, 600 * 1000 * 1000 }; /* longer than every retry */
    nanosleep(&pause, NULL);
}

static void test_xusb(void)
{
    /* A wired Xbox 360 controller (045e:028e): four vendor interfaces, the
     * first the pad's (ff/5d/01) with its class descriptor (type 0x21,
     * subtype 1 at offset 4), then audio, plug-in modules and security. */
    static const uint8_t pad_config[] = {
        0x09,0x02,0x99,0x00,0x04,0x01,0x00,0xa0,0xfa,
        0x09,0x04,0x00,0x00,0x02,0xff,0x5d,0x01,0x00,
        0x11,0x21,0x00,0x01,0x01,0x25,0x81,0x14,0x00,0x00,0x00,0x00,0x13,0x01,0x08,0x00,0x00,
        0x07,0x05,0x81,0x03,0x20,0x00,0x04, 0x07,0x05,0x01,0x03,0x20,0x00,0x08,
        0x09,0x04,0x01,0x00,0x04,0xff,0x5d,0x03,0x00,
        0x1b,0x21,0x00,0x01,0x01,0x01,0x82,0x40,0x01,0x02,0x20,0x16,0x83,0x00,0x00,0x00,0x00,0x00,0x00,
        0x16,0x03,0x00,0x00,0x00,0x00,0x00,0x00,
        0x07,0x05,0x82,0x03,0x20,0x00,0x02, 0x07,0x05,0x02,0x03,0x20,0x00,0x04,
        0x07,0x05,0x83,0x03,0x20,0x00,0x40, 0x07,0x05,0x03,0x03,0x20,0x00,0x10,
        0x09,0x04,0x02,0x00,0x01,0xff,0x5d,0x02,0x00, 0x09,0x21,0x00,0x01,0x01,0x22,0x84,0x07,0x00,
        0x07,0x05,0x84,0x03,0x20,0x00,0x10,
        0x09,0x04,0x03,0x00,0x00,0xff,0xfd,0x13,0x04, 0x06,0x41,0x00,0x01,0x01,0x03 };
    /* The Stage Tour guitar in PC mode (3958:1000), as the reporter's probe
     * shows it: one ff/5d/01 interface, IN 0x81 and OUT 0x02 of 64 bytes.
     * Subtype 7, a guitar (alternate), stands in for its own. */
    static const uint8_t guitar_config[] = {
        9,2, 49,0, 1,1,0,0x80,50,
        9,4,0,0,2,0xff,0x5d,0x01,0,
        0x11,0x21,0x00,0x01,0x07,0x25,0x81,0x14,0,0,0,0,0x13,0x02,0x08,0,0,
        7,5,0x81,3,64,0,1, 7,5,0x02,3,64,0,8 };
    PwUsbHid hid;
    PwUsbXusbState state;
    uint8_t buf[PW_USB_PACKET_MAX];
    int before = claims;

    assert(sizeof(pad_config) == 0x99);
    device_class = 0xff;
    iface = 0;
    use(pad_config, sizeof(pad_config), NULL, 0, 0x045e, 0x028e);
    skips = 0;
    assert(pw_usb_hid_open_all(&set, "045E:028E", record_skip) == 1 && !skips && claims == before + 1);
    hid = set.devices[0];
    assert(hid.xusb && hid.subtype == 1 && hid.interface_number == 0 && hid.endpoint == 0x81 &&
           hid.out_endpoint == 0x01 && hid.packet_size == 32 && !hid.length);
    pw_usb_set_close(&set);
    /* auto picks it up as well, though its device class is the vendor's.
     * (The other fake device answers with the same descriptors.) */
    assert(pw_usb_hid_open_all(&set, "auto", record_skip) == 2 && set.devices[0].xusb && set.devices[1].xusb);
    pw_usb_set_close(&set);

    use(guitar_config, sizeof(guitar_config), NULL, 0, 0x3958, 0x1000);
    ep = 0x81;
    mps = 64;
    assert(single(&hid, "3958:1000"));
    assert(hid.xusb && hid.subtype == 7 && hid.out_endpoint == 0x02 && hid.packet_size == 64);
    hid.interrupt = xusb_transfer;
    /* A state report: A and up held, 0x0800 (no button) dropped, a full
     * left trigger, the left stick hard left and up. */
    const uint8_t report[20] = { 0,0x14, 0x01,0x18, 0xff,0x00, 0x00,0x80, 0xff,0x7f, 0x34,0x12, 0xcc,0xed };
    memset(packet, 0, sizeof(packet));
    memcpy(packet, report, sizeof(report));
    got = 20;
    assert(pw_usb_hid_read(&hid, buf) == 20 && !memcmp(buf, report, 20));
    assert(pw_usb_xusb_state(buf, 20, &state));
    assert(state.buttons == 0x1001 && state.left_trigger == 255 && !state.right_trigger &&
           state.thumb_lx == -32768 && state.thumb_ly == 32767 && state.thumb_rx == 0x1234 && state.thumb_ry == -4660);
    got = 19; /* cut short */
    assert(!pw_usb_hid_read(&hid, buf));
    unsigned unknown = hid.unknown_ids;
    const uint8_t led_status[3] = { 1,3,6 }, rumble_status[3] = { 3,3,0 };
    memcpy(packet, led_status, 3);
    got = 3;
    assert(!pw_usb_hid_read(&hid, buf));
    memcpy(packet, rumble_status, 3);
    assert(!pw_usb_hid_read(&hid, buf) && hid.unknown_ids == unknown + 2);
    assert(!pw_usb_xusb_state(report, 19, NULL) && pw_usb_xusb_state(report, 32, NULL));

    /* Output: the LED, then the newest rumble, and close stops the motors. */
    atomic_store(&sends, 0);
    pw_usb_xusb_led(&hid, 7);
    wait_sends(1);
    assert(!memcmp(sent[0], (uint8_t[]){ 1,3,7 }, 3));
    pw_usb_xusb_rumble(&hid, 0x80, 0x40);
    wait_sends(2);
    assert(!memcmp(sent[1], (uint8_t[]){ 0,8,0,0x80,0x40,0,0,0 }, 8));
    close_single(&hid);
    assert(atomic_load(&sends) == 3 && !memcmp(sent[2], (uint8_t[]){ 0,8,0,0,0,0,0,0 }, 8) && !hid.writer);
    /* A device that refuses output stays open; a refused message is tried
     * again eight times in all, and idle motors need no stop. */
    assert(single(&hid, "3958:1000"));
    hid.interrupt = xusb_transfer;
    atomic_store(&sends, 0);
    atomic_store(&out_status, -1);
    pw_usb_xusb_rumble(&hid, 1, 1);
    wait_sends(8);
    settle();
    assert(atomic_load(&sends) == 8);
    got = 20;
    memcpy(packet, report, sizeof(report));
    status = 0;
    assert(pw_usb_hid_read(&hid, buf) == 20);
    /* A refused stop is tried again until the device takes it. */
    pw_usb_xusb_rumble(&hid, 0x60, 0);
    wait_sends(9);
    atomic_store(&out_status, 0);
    wait_sends(10);
    assert(!memcmp(sent[9], (uint8_t[]){ 0,8,0,0x60,0,0,0,0 }, 8));
    atomic_store(&out_status, -1);
    pw_usb_xusb_rumble(&hid, 0, 0);
    wait_sends(11);
    atomic_store(&out_status, 0);
    wait_sends(12);
    settle();
    assert(!memcmp(sent[11], (uint8_t[]){ 0,8,0,0,0,0,0,0 }, 8));
    close_single(&hid);
    assert(atomic_load(&sends) == 12 && hid.unwritten == 10);
    /* Once the system takes the device back, nothing more is sent, not
     * even the stop at close. */
    assert(single(&hid, "3958:1000"));
    hid.interrupt = xusb_transfer;
    got = 0; /* the reader idles */
    atomic_store(&sends, 0);
    assert(!pw_usb_hid_poll(&hid, buf));
    pw_usb_xusb_rumble(&hid, 0x40, 0x40);
    wait_sends(1);
    int owner = atomic_load(&owned);
    atomic_store(&owned, 2);
    while (pw_usb_hid_poll(&hid, buf) >= 0) sched_yield();
    assert(hid.revoked);
    settle();
    int taken = atomic_load(&sends);
    pw_usb_xusb_rumble(&hid, 0x80, 0x80);
    settle();
    close_single(&hid);
    assert(atomic_load(&sends) == taken);
    atomic_store(&owned, owner);
    /* Output without an OUT endpoint, or after close, goes nowhere. */
    pw_usb_xusb_rumble(&hid, 9, 9);
    assert(!hid.writer);

    /* An OUT endpoint too small for the rumble message is not used. */
    uint8_t cut[sizeof(guitar_config)];
    memcpy(cut, guitar_config, sizeof(cut));
    cut[46] = 4;
    use(cut, sizeof(cut), NULL, 0, 0x3958, 0x1000);
    assert(single(&hid, "3958:1000") && hid.xusb && !hid.out_endpoint);
    close_single(&hid);
    /* Nor is an endpoint address with reserved bits. */
    cut[46] = 64;
    cut[37] = 0x91;
    use(cut, sizeof(cut), NULL, 0, 0x3958, 0x1000);
    skips = 0;
    assert(!pw_usb_hid_open_all(&set, "3958:1000", record_skip) && skips == 1 &&
           !strcmp(skipped, "no Xbox 360 input endpoint"));
    /* A bus that takes none (PlayStation controllers), or fewer than are
     * plugged in, leaves the rest unclaimed. */
    use(guitar_config, sizeof(guitar_config), NULL, 0, 0x3958, 0x1000);
    before = claims;
    skips = 0;
    assert(!pw_usb_hid_open_with(&set, "3958:1000", record_skip, 0) && skips == 1 &&
           !strcmp(skipped, "Xbox 360 controllers off") && claims == before);
    assert(pw_usb_hid_open_with(&set, "auto", record_skip, 1) == 1 && skips == 2 &&
           !strcmp(skipped, "Xbox 360 controller limit") && claims == before + 1);
    pw_usb_set_close(&set);
    /* Without an input endpoint there is nothing to read. */
    memcpy(cut, guitar_config, sizeof(cut));
    cut[37] = 0x01; /* the IN endpoint becomes a second OUT one */
    use(cut, sizeof(cut), NULL, 0, 0x3958, 0x1000);
    skips = 0;
    assert(!pw_usb_hid_open_all(&set, "3958:1000", record_skip) && skips == 1 &&
           !strcmp(skipped, "no Xbox 360 input endpoint"));
    /* Not every vendor interface is an Xbox 360 one. */
    cut[37] = 0x81;
    cut[16] = 0x02; /* ff/5d/02 */
    use(cut, sizeof(cut), NULL, 0, 0x3958, 0x1000);
    assert(!pw_usb_hid_open_all(&set, "3958:1000", record_skip) && skips == 2 && !strcmp(skipped, "no HID interface"));
    /* Sony's stay the system's, whatever their interfaces. */
    use(guitar_config, sizeof(guitar_config), NULL, 0, 0x054c, 0x1000);
    before = opens;
    assert(!pw_usb_hid_open_all(&set, "054C:1000", record_skip) && skips == 3 &&
           !strcmp(skipped, "reserved for system") && opens == before);
    device_class = 0;
    ep = 0x82;
    mps = 32;
    assert(!lists && inits == exits && opens == closes);
}

int main(void)
{
    PwUsbHid hid;
    uint8_t buf[PW_USB_PACKET_MAX];
    const char *id = "1209:4F54";
    assert(!single(&hid, NULL) && !single(&hid, "1"));
    assert(!single(&hid, "1209:4f54x") && !single(&hid, "1209:4G54") && !modules);
    assert(!single(&hid, "1209:1234") && !opens);
    setup(radio, sizeof(radio));
    descriptor[3] = 6; /* keyboard usage, even without the boot protocol */
    assert(!single(&hid, id) && !claims);
    descriptor[3] = 2;
    assert(!single(&hid, id) && !claims);
    setup(radio, sizeof(radio) - 1);
    assert(!single(&hid, id) && !claims);
    setup(radio, sizeof(radio));
    config[34] = 0;
    assert(!single(&hid, id) && !claims);
    config[34] = 9;
    config[54] = 2; /* output only */
    assert(!single(&hid, id) && !claims);
    config[54] = 0x82;
    busy = -6;
    assert(!single(&hid, id) && claims == 1 && !releases);
    busy = 0;
    assert(single(&hid, id));
    assert(hid.vid == 0x1209 && hid.pid == 0x4f54 && hid.version == 0x0201);
    assert(hid.length == sizeof(radio) && !memcmp(hid.descriptor, radio, sizeof(radio)));
    packet[0] = 1; packet[2] = 128; packet[17] = 0xff; packet[18] = 7;
    got = 19;
    assert(pw_usb_hid_read(&hid, buf) == 19 && !memcmp(buf, packet, 19));
    got = 18;
    assert(!pw_usb_hid_read(&hid, buf));
    got = 32; /* endpoint padding */
    assert(pw_usb_hid_read(&hid, buf) == 19);
    close_single(&hid);
    close_single(&hid);
    setup(numbered, sizeof(numbered));
    internal_only = 1;
    assert(single(&hid, "1209:4f54"));
    assert(internal_lookups == 1);
    got = 2;
    assert(!pw_usb_hid_read(&hid, buf)); /* unknown report ID */
    packet[0] = 7;
    assert(pw_usb_hid_read(&hid, buf) == 2 && buf[0] == 7);
    status = (int)0x80240007u;
    assert(!pw_usb_hid_read(&hid, buf));
    status = (int)0x80240004u;
    assert(pw_usb_hid_read(&hid, buf) < 0);
    close_single(&hid);
    assert(!lists && inits == exits && opens == closes && releases == 2);
    test_reader();
    test_set();
    test_reported();
    test_xusb();
    puts("USB HID passed: selection, composite interfaces, descriptors, reports, cleanup");
    return 0;
}
