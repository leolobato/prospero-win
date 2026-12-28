/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Built without __PROSPERO__ (Makefile), so pw_dnsapi_libc.c leaves
 * pw_dnsapi_get_server NULL until a test installs its own backend, and the
 * calls below reach it and not a real resolver. */
#include <arpa/inet.h>
#include <assert.h>
#include <netdb.h>
#include <netinet/in.h>
#include <resolv.h>
#include <stdio.h>
#include <string.h>

#include "../wine/ps5/pw_dnsapi_resolver.h"

struct __res_state *__res_state(void);
int __res_init(void);
int __res_query(const char *, int, int, unsigned char *, int);

/* A backend as the console's: WHICH 0 (primary) answers PRIMARY, WHICH 1
 * (secondary) answers SECONDARY, either may be empty or NULL for "none
 * configured"; anything else fails the call outright. */
static const char *primary;
static const char *secondary;
static int fail_call;
/* volatile: fake_get_server is reached only through the function pointer,
 * by __res_init() in another translation unit; without it gcc -O2 does not
 * reload calls after that call and the assertions below see it as still 0. */
static volatile int calls;

static int fake_get_server(int which, char out[16])
{
    const char *value = which ? secondary : primary;

    calls++;
    if (fail_call) return -1;
    strcpy(out, value ? value : "");
    return 0;
}

static void reset(const char *primary_dns, const char *secondary_dns)
{
    primary = primary_dns;
    secondary = secondary_dns;
    fail_call = 0;
    calls = 0;
    pw_dnsapi_get_server = fake_get_server;
}

static void test_both_servers(void)
{
    reset("192.0.2.1", "192.0.2.2");
    assert(!__res_init());
    assert(calls == 2);
    assert(__res_state()->options & RES_INIT);
    assert(__res_state()->nscount == 2);
    assert(__res_state()->nsaddr_list[0].sin_family == AF_INET);
    assert(ntohs(__res_state()->nsaddr_list[0].sin_port) == 53);
    assert(__res_state()->nsaddr_list[0].sin_addr.s_addr == inet_addr("192.0.2.1"));
    assert(__res_state()->nsaddr_list[1].sin_addr.s_addr == inet_addr("192.0.2.2"));
}

static void test_primary_only(void)
{
    reset("192.0.2.1", NULL);
    assert(!__res_init());
    assert(__res_state()->nscount == 1);
    assert(__res_state()->nsaddr_list[0].sin_addr.s_addr == inet_addr("192.0.2.1"));
}

static void test_no_servers_configured(void)
{
    reset(NULL, NULL);
    assert(!__res_init());
    assert(__res_state()->nscount == 0);
}

static void test_zero_address_is_not_a_server(void)
{
    /* A console with no DNS configured could answer "0.0.0.0" instead of
     * an empty string; either way that is not a usable server. */
    reset("0.0.0.0", "192.0.2.2");
    assert(!__res_init());
    assert(__res_state()->nscount == 1);
    assert(__res_state()->nsaddr_list[0].sin_addr.s_addr == inet_addr("192.0.2.2"));
}

static void test_backend_failure_is_not_a_server(void)
{
    reset("192.0.2.1", "192.0.2.2");
    fail_call = 1;
    assert(!__res_init());
    assert(__res_state()->nscount == 0);
}

static void test_no_backend_installed(void)
{
    pw_dnsapi_get_server = NULL;
    assert(!__res_init());
    assert(__res_state()->nscount == 0);
}

static void test_query_fails_cleanly(void)
{
    unsigned char buf[64];

    reset("192.0.2.1", "192.0.2.2");
    assert(__res_init() == 0);
    h_errno = 0;
    assert(__res_query("example.com", ns_c_in, ns_t_a, buf, sizeof(buf)) == -1);
    assert(h_errno == NO_RECOVERY);
}

int main(void)
{
    test_both_servers();
    test_primary_only();
    test_no_servers_configured();
    test_zero_address_is_not_a_server();
    test_backend_failure_is_not_a_server();
    test_no_backend_installed();
    test_query_fails_cleanly();
    puts("pw_dnsapi_libc: ok");
    return 0;
}
