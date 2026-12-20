#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the credential functions' mount manager open (patch 1075) without a mount manager.

advapi32's four host credential functions open the mount manager device
(\\\\.\\MountPointManager) to reach the host credential store, and their callers
take only ERROR_NOT_SUPPORTED to mean "no host store, use the registry". In a
title mountmgr.sys does not run, so the open fails with ERROR_FILE_NOT_FOUND:
CredEnumerateW then failed with error 2 even when the registry store held the
credentials asked for. Xbox Live sign-in (XAL) never found the device key it had
just written and signed the player out.

With the patch a missing device (file or path not found) is ERROR_NOT_SUPPORTED
and the registry store answers on its own; any other open failure keeps its
error, and with a mount manager the host store is still used. CredEnumerateW
sizes its buffer in one pass and fills it in a second: when the first pass found
no host store, the second does not add host credentials it has no room for, even
if the device appeared in between. The control runs the code the patch removes:
CredEnumerateW fails with error 2.

cred.c is a stock Wine file, so the helper, the opens and CredEnumerateW's two
passes are taken from the patch's sides, without a Wine checkout, and run in a
model of the Win32 calls and the host store."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1075-advapi32-use-the-registry-store-when-there-is-no-mount-manager.patch"
HELPER = "static HANDLE open_mount_manager(void)"
HOST_FUNCTIONS = ("host_write_credential", "host_delete_credential", "host_enumerate_credentials",
                  "host_read_credential")
CHECK = "if (mgr == INVALID_HANDLE_VALUE) return GetLastError();"
SIZING = "ret = host_enumerate_credentials(Filter, NULL, NULL, &len, Count);"
FILLING = "ret = host_enumerate_credentials(Filter, *Credentials, buffer, &len, Count);"


def side(patch, marker):
    """One side of the patch: its context lines and the lines starting with marker."""
    out = []
    for line in patch.splitlines():
        if line.startswith(("+++", "---", "@@", "diff ", "index ")):
            continue
        if line.startswith(" ") or line.startswith(marker):
            out.append(line[1:])
    return "\n".join(out)


def block(source, start_text):
    """The statement that starts on the line holding start_text: an if and its braced body."""
    at = source.index(start_text)
    start = source.rindex("\n", 0, at) + 1
    if "if (" not in source[start:at]:  # start_text is inside the if's body: step back to the if
        start = source.rindex("if (", 0, at)
        start = source.rindex("\n", 0, start) + 1
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def function(source, signature):
    match = re.search(r"^" + re.escape(signature), source, re.M)
    assert match, signature
    end = source.index("\n{", match.start()) + 2
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


def hunks(patch):
    """Each hunk's header function name and its new side."""
    out = []
    for chunk in re.split(r"^@@", patch, flags=re.M)[1:]:
        header, _, body = chunk.partition("\n")
        new = "\n".join(line[1:] for line in body.splitlines() if line[:1] in (" ", "+"))
        out.append((header, new))
    return out


HARNESS = r'''
#include <assert.h>
#include <stdio.h>

typedef void *HANDLE;
typedef int BOOL;
typedef unsigned int DWORD;
typedef unsigned short WCHAR;
typedef struct { int unused; } CREDENTIALW, *PCREDENTIALW;
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(long)-1)
#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_NOT_SUPPORTED 50
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_SHARE_READ 1
#define FILE_SHARE_WRITE 2
#define OPEN_EXISTING 3
#define MOUNTMGR_DOS_DEVICE_NAME u"\\\\.\\MountPointManager"
#define WARN(...) ((void)0)

static DWORD open_error;          /* 0: the device opens */
static DWORD last_error;
static DWORD GetLastError(void) { return last_error; }
static void SetLastError(DWORD err) { last_error = err; }
static HANDLE CreateFileW(const WCHAR *name, DWORD access, DWORD share, void *sa, DWORD disposition, DWORD flags,
                          HANDLE template)
{
    (void)name; (void)access; (void)share; (void)sa; (void)disposition; (void)flags; (void)template;
    if (!open_error) return (HANDLE)0x40;
    last_error = open_error;
    return INVALID_HANDLE_VALUE;
}

/*HELPER*/

/* The host store holds one credential of 100 bytes. With a buffer, it is
 * written at the buffer's end, which must still be inside what was sized. */
static unsigned sized, written;
static DWORD host_enumerate_credentials(const WCHAR *Filter, CREDENTIALW **Credentials, char *buffer, DWORD *len,
                                        DWORD *Count)
{
    HANDLE mgr;
    (void)Filter; (void)Credentials; (void)buffer; (void)len;
/*OPEN*/
    (void)mgr;
    if (buffer) written += 100; else sized += 100;
    ++*Count;
    return ERROR_SUCCESS;
}

/* CredEnumerateW's two passes, the registry store having found one credential:
 * the device may appear between them (open_after). */
static DWORD cred_enumerate(DWORD open_before, DWORD open_after)
{
    const WCHAR *Filter = 0;
    PCREDENTIALW list[1], **Credentials = (PCREDENTIALW **)&list;
    char space[1], *buffer = space;
    DWORD ret = ERROR_SUCCESS, len = 0, count = 1, *Count = &count;
    BOOL host_store = TRUE;
    (void)host_store;
    sized = written = 0;
    open_error = open_before;
/*SIZING*/
    if (ret != ERROR_SUCCESS) return ret;
    open_error = open_after;
    count = 1;
/*FILLING*/
    if (ret == ERROR_SUCCESS) assert(written <= sized);
    return ret;
}

#ifndef CONTROL
static DWORD open_result(DWORD err)
{
    HANDLE mgr;
    open_error = err; last_error = 0;
    mgr = open_mount_manager();
    if (mgr != INVALID_HANDLE_VALUE) return ERROR_SUCCESS;
    return GetLastError();
}
#endif

int main(void)
{
#ifdef CONTROL
    printf("control: without a mount manager %u\n", cred_enumerate(ERROR_FILE_NOT_FOUND, ERROR_FILE_NOT_FOUND));
    return 0;
#else
    /* no device: no host store; another failure keeps its error; a device opens */
    assert(open_result(ERROR_FILE_NOT_FOUND) == ERROR_NOT_SUPPORTED);
    assert(open_result(ERROR_PATH_NOT_FOUND) == ERROR_NOT_SUPPORTED);
    assert(open_result(ERROR_ACCESS_DENIED) == ERROR_ACCESS_DENIED);
    assert(open_result(0) == ERROR_SUCCESS);
    /* CredEnumerateW without a mount manager answers from the registry store */
    assert(cred_enumerate(ERROR_FILE_NOT_FOUND, ERROR_FILE_NOT_FOUND) == ERROR_SUCCESS && sized == 0 && written == 0);
    /* with one, the host store is still used, in both passes */
    assert(cred_enumerate(0, 0) == ERROR_SUCCESS && sized == 100 && written == 100);
    /* the device appearing between the passes adds nothing the buffer has no room for */
    assert(cred_enumerate(ERROR_FILE_NOT_FOUND, 0) == ERROR_SUCCESS && written == 0);
    /* a device that can't be opened for another reason fails the call */
    assert(cred_enumerate(ERROR_ACCESS_DENIED, ERROR_ACCESS_DENIED) == ERROR_ACCESS_DENIED);
    return 0;
#endif
}
'''


def build_and_run(folder, name, parts, defines=()):
    text = HARNESS
    for key, value in parts.items():
        text = text.replace(f"/*{key}*/", value)
    (folder / f"{name}.c").write_text(text)
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable"]
    command += [f"-D{d}" for d in defines]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    return subprocess.run([str(folder / name)], check=True, capture_output=True, text=True).stdout


def main():
    patch = FIX.read_text()
    new, old = side(patch, "+"), side(patch, "-")
    # Each of the four host functions opens through the helper and keeps its
    # GetLastError() check, which the helper sets; none opens the device itself.
    opens = [(header, body) for header, body in hunks(patch) if "mgr = open_mount_manager();" in body]
    assert len(opens) == 4, len(opens)
    for name in HOST_FUNCTIONS:
        assert any(name in header for header, _ in opens) or f"static DWORD {name}(" in "".join(
            body for _, body in opens), name
    for _, body in opens:
        assert "mgr = open_mount_manager();\n    " + CHECK in body, body
    added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++"))
    assert "CreateFileW( MOUNTMGR_DOS_DEVICE_NAME" not in added.replace(function(new, HELPER), "")
    assert old.count("CreateFileW( MOUNTMGR_DOS_DEVICE_NAME") == 4
    parts = {
        "HELPER": function(new, HELPER),
        "OPEN": "    mgr = open_mount_manager();\n    " + CHECK,
        "SIZING": block(new, SIZING),
        "FILLING": block(new, FILLING),
    }
    control = {
        "HELPER": "",
        "OPEN": "    mgr = CreateFileW( MOUNTMGR_DOS_DEVICE_NAME, GENERIC_READ|GENERIC_WRITE, "
                "FILE_SHARE_READ|FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0 );\n    " + CHECK,
        "SIZING": block(old, SIZING),
        "FILLING": block(old, FILLING),
    }
    assert "host_store" in parts["FILLING"] and "host_store" not in control["FILLING"]
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        build_and_run(folder, "cred", parts)
        out = build_and_run(folder, "cred-control", control, ["CONTROL"])
        assert out == "control: without a mount manager 2\n", out
    print("wine credentials without a mount manager passed: a missing mount manager is no host store and other "
          "open failures keep their error in all four host credential functions, CredEnumerateW answers from the "
          "registry store, uses the host store when the mount manager runs and adds nothing unsized when it "
          "appears between the passes; the control without 1075 fails with error 2")


if __name__ == "__main__":
    main()
