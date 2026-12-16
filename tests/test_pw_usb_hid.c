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
static int active(void *h, int i) { assert(h && i == 1); return atomic_load(&owned); }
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
    if (reserved && dev == &other) { d[8] = 0x4c; d[9] = 5; }
    d[16] = serials;
    memcpy(out, d, sizeof(d));
    return 0;
}
static int open_device(void *dev, void **h) { if (fail_first && dev == &other) return -1; *h = dev; opens++; return 0; }
static void close_device(void *h) { assert(h != NULL); closes++; }
static int claim(void *h, int i) { assert(h != NULL && i == 1); claims++; return busy; }
static int release(void *h, int i) { assert(h != NULL && i == 1); releases++; return 0; }
static int control(void *h, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   uint8_t *data, uint16_t size, unsigned timeout)
{
    assert(h != NULL && request == 6 && timeout);
    if (value == 0x0300) { memcpy(data, (uint8_t[]){4,3,9,4}, 4); return 4; }
    if (value >= 0x0301 && value <= 0x0303) {
        int key = serials == 1 && h == &device ? 65 : 66;
        if (serials == 3) key = h == &device ? 65 : 66 + ((int *)h - more);
        memcpy(data, (uint8_t[]){4,3,key,0}, 4);
        return 4;
    }
    if (type == 0x80 && value == 0x0200 && !index) {
        assert(size == 9 || size == sizeof(config));
        memcpy(data, config, size);
    } else {
        assert(type == 0x81 && value == 0x2200 && index == 1 && size == (config[11] ? config[25] : config[50]));
        memcpy(data, descriptor, size);
    }
    return size;
}
static int interrupt(void *h, uint8_t ep, uint8_t *data, int size, int *count, unsigned timeout)
{
    assert(h != NULL && ep == 0x82 && size == 32 && timeout > 50 && timeout <= 150);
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
    puts("USB HID passed: selection, composite interfaces, descriptors, reports, cleanup");
    return 0;
}
