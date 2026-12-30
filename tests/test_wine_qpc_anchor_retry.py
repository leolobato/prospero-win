#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run ps5_qpc_anchor, whole in patch 1080's hunk, on a TSC the test plays.

- One interrupt between the two TSC readings doesn't cost the anchor: the
  readings are taken again, and the anchor sits between two that are close.
- A clock that never gives two close readings still ends in STATUS_RETRY.
- The old side of the patch, the control, gives STATUS_RETRY for the first
  interrupt, which makes RtlQueryPerformanceCounter leave the TSC for good."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine/patches/1080-ntdll-ps5-keep-the-tsc-clock-after-an-interrupt.patch"

HARNESS = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pw_qpc_clock.h"

#define STATUS_SUCCESS 0
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_RETRY 0xc000022du
typedef unsigned int NTSTATUS;

static uint64_t tsc = 1000000000;
static int interrupted, readings;
static void read_tsc( unsigned *lo, unsigned *hi )
{
    /* 0.1 us apart; an interrupt before the second reading of a pair takes 40 us */
    tsc += 160;
    if (++readings % 2 == 0 && interrupted) { interrupted--; tsc += 64000; }
    *lo = (unsigned)tsc; *hi = (unsigned)(tsc >> 32);
}
static uint64_t monotonic_counter(void) { return tsc / 160; }
@FUNCTION@

int main(void)
{
    struct pw_qpc_anchor anchor;
    setenv( "PW_QPC_TSC_VALIDATED", "1", 1 );
    setenv( "PW_QPC_TSC_HZ", "1600000000", 1 );
    memset( &anchor, 0, sizeof(anchor) );
    assert( ps5_qpc_anchor( &anchor ) == STATUS_SUCCESS );
    interrupted = 1;
    const NTSTATUS once = ps5_qpc_anchor( &anchor );
    /* the counter is from the same try as the two readings, not from before the interrupt */
    assert( once || anchor.tsc / 160 == anchor.counter );
    interrupted = 1000000;
    readings = 0;
    assert( ps5_qpc_anchor( &anchor ) == STATUS_RETRY && readings <= 1000 );
    printf( "%x\n", once );
    return 0;
}
'''


def side(sign):
    lines = PATCH.read_text().split("\n@@", 1)[1].splitlines()[1:]
    source = "\n".join(x[1:] for x in lines if x.startswith((" ", sign)) or x == "")
    start = source.index("NTSTATUS ps5_qpc_anchor( void *args )")
    function = source[start:source.index("\n}", start) + 2]
    function = function.replace("#if defined(__PROSPERO__) && defined(__x86_64__)", "#if 1")
    function, count = re.subn(r'__asm__ volatile\( "lfence; rdtsc"[^;]*\);', "read_tsc( &lo, &hi );", function)
    assert count == 2
    return function


def run(folder, name, sign):
    source = Path(folder) / (name + ".c")
    source.write_text(HARNESS.replace("@FUNCTION@", side(sign)))
    command = shlex.split(os.environ.get("CC", "cc"))
    command += shlex.split(os.environ.get("CFLAGS", "-O2 -g -Wall -Wextra -Werror"))
    command += ["-std=gnu11", "-I", str(ROOT / "wine/ps5/time"), str(source), "-o", str(source.with_suffix(""))]
    subprocess.run(command, check=True)
    return subprocess.run([str(source.with_suffix(""))], check=True, capture_output=True, text=True, timeout=60).stdout.strip()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="pw-qpc-anchor-") as directory:
        control, fixed = run(directory, "control", "-"), run(directory, "fixed", "+")
    assert control == "c000022d" and fixed == "0", (control, fixed)
    print("TSC clock: an interrupt between the readings is read again; the control without 1080 gives the clock up")
