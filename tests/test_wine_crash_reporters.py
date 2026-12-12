#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Patch 1060: the exec chain refuses crash reporters by name.

Unity's UnityCrashHandler64/32.exe, Unreal's CrashReportClient.exe and
Crashpad's crashpad_handler.exe are matched on the file name after the last
\\ or /, in any letter case, and only whole names: a near name or a folder
named like a reporter goes through the chain as before. The refusal comes
after the Windows-folder refusal and before the refused-program note, so a
crash reporter is never queued and never noted.

The name check runs here as written in the patch, compiled with counted
UTF-16 strings that carry no terminating NUL."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine/patches/1060-ntdll-ps5-leave-crash-reporters-out-of-the-exec-chain.patch"


def new_side(text, path):
    """The new side of every hunk that changes path, in order."""
    diff = text.split("diff --git a/" + path + " ", 1)[1].split("\ndiff --git ", 1)[0]
    lines = []
    for hunk in diff.split("\n@@")[1:]:
        lines += [x[1:] for x in hunk.splitlines()[1:] if x.startswith((" ", "+")) or x == ""]
    return "\n".join(lines)


source = new_side(PATCH.read_text(), "dlls/ntdll/unix/process.c")
start = source.index("static BOOL ps5_chain_crash_reporter(")
end = source.index("\n}\n", start) + 3
CHECK = source[start:end]

# The order inside ps5_exec_chain: Windows folder, then crash reporters, then the refused note.
windir = source.index("return STATUS_NOT_SUPPORTED;", source.index("static NTSTATUS ps5_exec_chain("))
reporter = source.index("if (ps5_chain_crash_reporter( image, image_len ))")
note = source.index("if (!request)", reporter)
assert windir < reporter < note, "crash reporters are refused after Windows programs and before the refused note"
refusal = source[reporter:note]
assert "return STATUS_NOT_SUPPORTED;" in refusal and "ps5_chain_note_refused" not in refusal

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wctype.h>
typedef unsigned short WCHAR;
typedef unsigned int DWORD;
typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/*CHECK*/

/* A counted string, as in a UNICODE_STRING: no NUL, and a guard character after it. */
static BOOL reporter(const char *path)
{
    WCHAR buffer[260];
    DWORD len = (DWORD)strlen(path), i;
    for (i = 0; i < len; i++) buffer[i] = (unsigned char)path[i];
    buffer[len] = 'x';
    return ps5_chain_crash_reporter(buffer, len);
}

int main(void)
{
    assert(reporter("Z:\\mnt\\usb1\\games\\hct\\UnityCrashHandler64.exe"));
    assert(reporter("C:\\Games\\UNITYCRASHHANDLER32.EXE"));
    assert(reporter("Z:/games/Engine/Binaries/Win64/CrashReportClient.exe"));
    assert(reporter("crashpad_handler.exe"));
    assert(reporter("D:\\x/Crashpad_Handler.exe"));

    assert(!reporter("Z:\\games\\hct\\HorizonChase.exe"));
    assert(!reporter("Z:\\games\\UnityCrashHandler64.exe.bak"));
    assert(!reporter("Z:\\games\\MyUnityCrashHandler64.exe"));
    assert(!reporter("Z:\\games\\UnityCrashHandler64.exe\\game.exe"));
    assert(!reporter("Z:\\games\\UnityCrashHandler64"));
    assert(!reporter("Z:\\games\\"));
    assert(!reporter(""));
    puts("crash reporters passed");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source_path, exe = Path(directory) / "reporters.c", Path(directory) / "reporters"
    source_path.write_text(HARNESS.replace("/*CHECK*/", CHECK))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    command += ["-std=gnu11", "-Wall", "-Werror"]
    subprocess.run(command + [str(source_path), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
