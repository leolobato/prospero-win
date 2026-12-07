/* SPDX-License-Identifier: LGPL-2.1-or-later
 * A reservation at a fixed address that Windows' 128 TiB address space has
 * but the host's may not (4-8 TiB, where an early mimalloc puts its
 * segments) succeeds, aligned like the address asked for, and commits and
 * takes writes (patch 1058: on the PS5, with 1 TiB, it failed). Where the
 * address is free, as on a PC, it lands there. A commit at an address no
 * reservation covers still fails, and so does one whose size wraps the
 * address space. With the argument "moved" (on a host with less than
 * 4 TiB, the PS5) the reservations must have been placed below 4 TiB, so
 * the run fails without the patch. The verdict also goes to <program>.txt
 * beside the program, for a run whose output nobody reads. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define SEGMENT (4u << 20)

static FILE *out;
static int moved;

static void say(const char *format, unsigned long long a, unsigned long long b)
{
    printf(format, a, b);
    if (out) fprintf(out, format, a, b);
}

static int try_reserve(ULONG_PTR address, DWORD type)
{
    unsigned char *base = VirtualAlloc((void *)address, SEGMENT, type, PAGE_READWRITE), *page;
    MEMORY_BASIC_INFORMATION mbi;
    int ok;

    say("beyond-reserve asked %#llx got %#llx\n", address, (ULONG_PTR)base);
    if (!base) return 0;
    ok = !((ULONG_PTR)base & (SEGMENT - 1));
    if (!ok) say("beyond-reserve misaligned %#llx %llu\n", (ULONG_PTR)base, 0);
    if (moved && (ULONG_PTR)base >= 0x40000000000ull)
    {
        say("beyond-reserve not moved %#llx %llu\n", (ULONG_PTR)base, 0);
        ok = 0;
    }
    page = type & MEM_COMMIT ? base : VirtualAlloc(base, 0x10000, MEM_COMMIT, PAGE_READWRITE);
    if (page != base)
    {
        say("beyond-reserve commit failed %#llx %llu\n", (ULONG_PTR)base, GetLastError());
        ok = 0;
    }
    else if (!VirtualAlloc(base + SEGMENT - 0x1000, 0x1000, MEM_COMMIT, PAGE_READWRITE))
    {
        say("beyond-reserve last page commit failed %#llx %llu\n", (ULONG_PTR)base, GetLastError());
        ok = 0;
    }
    else
    {
        base[SEGMENT - 1] = 0x77;
        page[0] = 0x5a;
        page[0xffff] = 0xa5;
        ok = ok && page[0] == 0x5a && page[0xffff] == 0xa5 && page[1] == 0;
        if (!VirtualQuery(base, &mbi, sizeof(mbi)) || mbi.AllocationBase != base || mbi.State != MEM_COMMIT)
        {
            say("beyond-reserve query wrong %#llx %llu\n", (ULONG_PTR)mbi.AllocationBase, mbi.State);
            ok = 0;
        }
    }
    if (!VirtualFree(base, 0, MEM_RELEASE)) ok = 0;
    return ok;
}

int main(int argc, char **argv)
{
    void *wrap;
    SIZE_T wrap_size = ~(SIZE_T)0;
    char path[MAX_PATH + 8];
    ULONG_PTR hint = 0x50000000000ull;   /* 5 TiB */
    int ok = 1;

    moved = argc > 1 && !strcmp(argv[1], "moved");
    if (GetModuleFileNameA(NULL, path, MAX_PATH))
    {
        strcat(path, ".txt");
        out = fopen(path, "w");
    }
    for (int round = 0; round < 3; round++, hint += SEGMENT)
        if (!try_reserve(hint, round == 2 ? MEM_RESERVE | MEM_COMMIT : MEM_RESERVE)) ok = 0;
    if (VirtualAlloc((void *)0x60000000000ull, 0x10000, MEM_COMMIT, PAGE_READWRITE))
    {
        say("beyond-reserve commit without a reservation succeeded %llu %llu\n", 0, 0);
        ok = 0;
    }
    wrap = VirtualAlloc((void *)(0x50000000000ull + 2), wrap_size, MEM_RESERVE, PAGE_READWRITE);
    if (wrap)
    {
        say("beyond-reserve wrapping size succeeded %#llx %llu\n", (ULONG_PTR)wrap, 0);
        VirtualFree(wrap, 0, MEM_RELEASE);
        ok = 0;
    }
    say(ok ? "beyond-reserve verdict=pass %llu %llu\n" : "beyond-reserve verdict=fail %llu %llu\n", 0, 0);
    if (out) fclose(out);
    return !ok;
}
