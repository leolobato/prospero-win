/*
 * PS5 backend for dnsapi's Unix side.
 *
 * Wine's dlls/dnsapi/libresolv.c implements dnsapi's whole unix_funcs table
 * (get_searchlist, get_serverlist, set_serverlist, query) on top of the
 * classic BSD resolver API (res_init/_res/res_query from <resolv.h>). That
 * file is compiled only when configure's link-only probe for that API
 * succeeds (HAVE_RESOLV); the PS5 payload SDK's libc has <resolv.h> (so the
 * struct/macro shapes below are its own, not invented here) but none of
 * res_init/res_query/__res_state actually defined, so the probe fails and
 * the file compiles to nothing - dnsapi.so is built but exports no unix
 * entry points at all, and the PRX link that needs __wine_unix_call_funcs
 * fails outright.
 *
 * This file supplies real definitions of exactly the symbols that probe is
 * checking for (__res_state/__res_init/__res_query - res_init and res_query
 * are #define'd to those in <resolv.h> unless __BIND_NOSTATIC), so the same
 * build forces HAVE_RESOLV on (ac_cv_have_resolv=none+required, build_wine_
 * ps5.sh) and gets dlls/dnsapi/libresolv.c's own portable fallback path
 * (plain _res.nscount / _res.nsaddr_list[], the same code already
 * exercised on desktop Linux, where HAVE_RES_GETSERVERS is "no" too) to do
 * the real work, rather than reimplementing dnsapi's unix_funcs table here.
 *
 * __res_init() populates _res.nsaddr_list[] from the console's own primary/
 * secondary DNS, read through sceNetCtlGetInfo behind pw_dnsapi_get_server
 * (pw_dnsapi_resolver.h) - the same public PS4/PS5 homebrew API (field
 * codes and the OrbisNetCtlInfo union match OpenOrbis's published
 * include/orbis/NetCtl.h) the game's own PS3-style NetCtl shim already
 * goes through for its other fields. __res_query() is intentionally not
 * implemented (raw record-type lookups are not what GetNetworkParams/
 * GetAdaptersAddresses need, and are not exercised by the "Initializing
 * network" hang this backs): it fails cleanly, the same spirit as the
 * existing 1004/1018 patches' clean-failure handling.
 */

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <resolv.h>
#include <stdint.h>
#include <string.h>

#include "pw_dnsapi_resolver.h"

#ifdef __PROSPERO__

/* PS4/PS5 homebrew's SceNetCtl.h (not shipped by this SDK's own headers;
 * declared the same way wine/ps5/pw_ws2_32_libc.c declares the libSceNet
 * resolver functions it needs - no official header available either).
 * Field codes and the union layout match OpenOrbis's published
 * include/orbis/NetCtl.h, which documents Sony's actual libSceNetCtl ABI. */
#define PW_NET_CTL_INFO_PRIMARY_DNS   17
#define PW_NET_CTL_INFO_SECONDARY_DNS 18

union pw_net_ctl_info
{
    uint32_t device;
    char     ether_addr[6];
    uint32_t mtu;
    uint32_t link;
    char     bssid[6];
    char     ssid[33];
    uint32_t wifi_security;
    uint8_t  rssi_dbm;
    uint8_t  rssi_percentage;
    uint8_t  channel;
    uint32_t ip_config;
    char     dhcp_hostname[256];
    char     pppoe_auth_name[128];
    char     ip_address[16];
    char     netmask[16];
    char     default_route[16];
    char     primary_dns[16];
    char     secondary_dns[16];
    uint32_t http_proxy_config;
    char     http_proxy_server[256];
    uint16_t http_proxy_port;
};

extern int32_t sceNetCtlGetInfo(int32_t code, union pw_net_ctl_info *info);

static int pw_console_get_server(int which, char out[16])
{
    union pw_net_ctl_info info;
    int32_t code = which ? PW_NET_CTL_INFO_SECONDARY_DNS : PW_NET_CTL_INFO_PRIMARY_DNS;

    if (sceNetCtlGetInfo(code, &info) < 0) return -1;
    memcpy(out, which ? info.secondary_dns : info.primary_dns, 16);
    out[15] = 0;
    return 0;
}

int (*pw_dnsapi_get_server)(int, char[16]) = pw_console_get_server;

#else
/* The host test installs a backend; without one no server is ever found. */
int (*pw_dnsapi_get_server)(int, char[16]) = NULL;
#endif

/* _Thread_local: dlls/dnsapi/libresolv.c's init_resolver() checks and sets
 * _res.options's RES_INIT bit with no locking of its own, on the assumption
 * (true on the BSDs and modern glibc, where __res_state()/_res is already
 * per-thread) that two threads calling it at once never interleave through
 * the same struct. wine/ps5/pw_ws2_32_libc.c's own h_errno-equivalent is
 * _Thread_local for the same reason. */
static _Thread_local struct __res_state pw_res_state;

struct __res_state *__res_state(void)
{
    return &pw_res_state;
}

/* No PS5 system PRX exports __h_errno (it's a libc-internal detail other
 * titles never needed at runtime), and dlls/dnsapi/libresolv.c's own
 * resolv_query() reads the h_errno macro unconditionally after any
 * res_query() call, successful or not - so this is needed regardless of
 * what __res_query() below does with it. */
static _Thread_local int pw_h_errno;

int *__h_errno(void)
{
    return &pw_h_errno;
}

static void pw_res_add_server(const char *dotted)
{
    struct in_addr addr;

    if (pw_res_state.nscount >= MAXNS) return;
    if (!dotted || !dotted[0]) return;
    if (inet_pton(AF_INET, dotted, &addr) != 1) return;
    if (addr.s_addr == 0) return;

    pw_res_state.nsaddr_list[pw_res_state.nscount].sin_family = AF_INET;
    pw_res_state.nsaddr_list[pw_res_state.nscount].sin_port = htons(53);
    pw_res_state.nsaddr_list[pw_res_state.nscount].sin_addr = addr;
    pw_res_state.nscount++;
}

int __res_init(void)
{
    char server[16];

    memset(&pw_res_state, 0, sizeof(pw_res_state));
    pw_res_state.options = RES_INIT | RES_DEFAULT;

    if (pw_dnsapi_get_server)
    {
        if (pw_dnsapi_get_server(0, server) == 0) pw_res_add_server(server);
        if (pw_dnsapi_get_server(1, server) == 0) pw_res_add_server(server);
    }

    return 0;
}

int __res_query(const char *name, int class, int type, unsigned char *answer, int anslen)
{
    (void)name; (void)class; (void)type; (void)answer; (void)anslen;
    h_errno = NO_RECOVERY;
    return -1;
}
