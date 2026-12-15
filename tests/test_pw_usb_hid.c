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
    9,4,0,0,1,3,1,1,0, 9,0x21,0x11,1,0,1,0x22,59,0, 7,5,0x81,3,8,0,4,
    9,4,1,0,1,3,0,0,0, 9,0x21,0x11,1,0,1,0x22,sizeof(radio),0, 7,5,0x82,3,32,0,4
};
static uint8_t descriptor[256], packet[32];
static int modules, inits, exits, opens, closes, claims, releases, lists, busy, got, status;
static int internal_only, internal_lookups;
static int device, other;
static void *devices[] = { &other, &device, NULL };

static void setup(const uint8_t *data, size_t size)
{
    memcpy(descriptor, data, size);
    config[50] = (uint8_t)size;
}
static int init(void) { inits++; return 0; }
static void finish(void) { exits++; }
static int list(void ***out) { *out = devices; lists++; return 2; }
static void unlist(void **l, int unref) { assert(l == devices && unref); lists--; }
static int describe(void *dev, void *out)
{
    uint8_t d[18] = { 18,1,0,2,0,0,0,64,9,0x12,0x54,0x4f,1,2,0,0,0,1 };
    if (dev == &other) d[8] = 8;
    memcpy(out, d, sizeof(d));
    return 0;
}
static int open_device(void *dev, void **h) { assert(dev == &device); *h = dev; opens++; return 0; }
static void close_device(void *h) { assert(h == &device); closes++; }
static int claim(void *h, int i) { assert(h == &device && i == 1); claims++; return busy; }
static int release(void *h, int i) { assert(h == &device && i == 1); releases++; return 0; }
static int control(void *h, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   uint8_t *data, uint16_t size, unsigned timeout)
{
    assert(h == &device && request == 6 && timeout);
    if (type == 0x80 && value == 0x0200 && !index) {
        assert(size == 9 || size == sizeof(config));
        memcpy(data, config, size);
    } else {
        assert(type == 0x81 && value == 0x2200 && index == 1 && size == config[50]);
        memcpy(data, descriptor, size);
    }
    return size;
}
static int interrupt(void *h, uint8_t ep, uint8_t *data, int size, int *count, unsigned timeout)
{
    assert(h == &device && ep == 0x82 && size == 32 && timeout > 50 && timeout <= 150);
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
    assert(h == &device && ep == 0x82 && size == 32 && timeout > 50 && timeout <= 150);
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
    assert(h == &device && ep == 0x82 && data && size == 32 && timeout);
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
    pw_usb_hid_close(arg);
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
        assert(pw_usb_hid_open(&hid, "1209:4F54"));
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
        pw_usb_hid_close(&hid);
        assert(!hid.reader && pw_usb_hid_poll(&hid, buf) < 0);
    }
    pthread_t closer;
    assert(pw_usb_hid_open(&hid, "1209:4F54"));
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

int main(void)
{
    PwUsbHid hid;
    uint8_t buf[PW_USB_PACKET_MAX];
    const char *id = "1209:4F54";
    assert(!pw_usb_hid_open(&hid, NULL) && !pw_usb_hid_open(&hid, "1"));
    assert(!pw_usb_hid_open(&hid, "1209:4f54x") && !pw_usb_hid_open(&hid, "1209:4G54") && !modules);
    assert(!pw_usb_hid_open(&hid, "1209:1234") && !opens);
    setup(radio, sizeof(radio));
    descriptor[3] = 6; /* keyboard usage, even without the boot protocol */
    assert(!pw_usb_hid_open(&hid, id) && !claims);
    descriptor[3] = 2;
    assert(!pw_usb_hid_open(&hid, id) && !claims);
    setup(radio, sizeof(radio) - 1);
    assert(!pw_usb_hid_open(&hid, id) && !claims);
    setup(radio, sizeof(radio));
    config[34] = 0;
    assert(!pw_usb_hid_open(&hid, id) && !claims);
    config[34] = 9;
    config[54] = 2; /* output only */
    assert(!pw_usb_hid_open(&hid, id) && !claims);
    config[54] = 0x82;
    busy = -6;
    assert(!pw_usb_hid_open(&hid, id) && claims == 1 && !releases);
    busy = 0;
    assert(pw_usb_hid_open(&hid, id));
    assert(hid.vid == 0x1209 && hid.pid == 0x4f54 && hid.version == 0x0201);
    assert(hid.length == sizeof(radio) && !memcmp(hid.descriptor, radio, sizeof(radio)));
    packet[0] = 1; packet[2] = 128; packet[17] = 0xff; packet[18] = 7;
    got = 19;
    assert(pw_usb_hid_read(&hid, buf) == 19 && !memcmp(buf, packet, 19));
    got = 18;
    assert(!pw_usb_hid_read(&hid, buf));
    got = 32; /* endpoint padding */
    assert(pw_usb_hid_read(&hid, buf) == 19);
    pw_usb_hid_close(&hid);
    pw_usb_hid_close(&hid);
    setup(numbered, sizeof(numbered));
    internal_only = 1;
    assert(pw_usb_hid_open(&hid, "1209:4f54"));
    assert(internal_lookups == 1);
    got = 2;
    assert(!pw_usb_hid_read(&hid, buf)); /* unknown report ID */
    packet[0] = 7;
    assert(pw_usb_hid_read(&hid, buf) == 2 && buf[0] == 7);
    status = (int)0x80240007u;
    assert(!pw_usb_hid_read(&hid, buf));
    status = (int)0x80240004u;
    assert(pw_usb_hid_read(&hid, buf) < 0);
    pw_usb_hid_close(&hid);
    assert(!lists && inits == exits && opens == closes && releases == 2);
    test_reader();
    puts("USB HID passed: selection, composite interfaces, descriptors, reports, cleanup");
    return 0;
}
