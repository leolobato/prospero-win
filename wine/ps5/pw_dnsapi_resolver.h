/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The backend behind dnsapi.prx's DNS server list (pw_dnsapi_libc.c): one
 * answer is a dotted-decimal IPv4 address, or an empty string when the
 * console has none for that field. On the console sceNetCtlGetInfo
 * answers; the host test installs a backend. */
#ifndef PW_DNSAPI_RESOLVER_H
#define PW_DNSAPI_RESOLVER_H

/* Fills OUT (at least 16 bytes) with the console's primary (WHICH 0) or
 * secondary (WHICH 1) DNS server, as a NUL-terminated dotted-decimal
 * string, or an empty string if the console has none configured for that
 * field; returns 0, or -1 on error (OUT's contents are then unspecified).
 * The host test sets it; on the console it is the sceNetCtlGetInfo
 * backend. */
extern int (*pw_dnsapi_get_server)(int which, char out[16]);

#endif
