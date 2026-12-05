#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run patch 1056's ps5_find_image against a real directory tree: on a PS5,
NtCreateUserProcess fails for a program that isn't there with the name
lookup's status, as Windows does, before the exec chain (0994) can record it
or the refused note (0997) can name it. Fallout Tactics' BOS.exe starts a
reg32.exe some copies don't ship; without 1056 the chain queued it, the game
was ended while it waited, and the title refused the missing program.

ps5_find_image is whole in the patch, so it is compiled here with stand-ins
for the ntdll types and for NtQueryAttributesFile, which answers as Wine's
does: STATUS_OBJECT_NAME_NOT_FOUND for a missing last component,
STATUS_OBJECT_PATH_NOT_FOUND for a missing folder, FILE_ATTRIBUTE_DIRECTORY
for a folder, and here STATUS_ACCESS_DENIED for any name with "locked" in
it. The NT names map Z:\\ to the host root. The test also checks that NtCreateUserProcess
asks ps5_find_image before ps5_exec_chain and returns its status. The
control, the same harness with ps5_find_image answering success as before
1056, fails."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine/patches/1056-ntdll-ps5-fail-to-start-a-program-that-is-not-there.patch"
PROCESS_C = "dlls/ntdll/unix/process.c"


def new_side(text, path):
    """The new side of every hunk that changes path, in order."""
    diff = text.split("diff --git a/" + path + " ", 1)[1].split("\ndiff --git ", 1)[0]
    lines = []
    for hunk in diff.split("\n@@")[1:]:
        lines += [x[1:] for x in hunk.splitlines()[1:] if x.startswith((" ", "+")) or x == ""]
    return "\n".join(lines)


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wctype.h>

typedef unsigned short WCHAR;
typedef unsigned int DWORD, ULONG;
typedef int NTSTATUS;
typedef unsigned long SIZE_T, ULONG_PTR;
typedef void *PVOID, *HANDLE;
typedef struct { unsigned short Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING;
typedef struct { ULONG Length; HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes;
                 PVOID SecurityDescriptor, SecurityQualityOfService; } OBJECT_ATTRIBUTES;
typedef struct { ULONG_PTR Attribute; SIZE_T Size; PVOID ValuePtr; SIZE_T *ReturnLength; } PS_ATTRIBUTE;
typedef struct { SIZE_T TotalLength; PS_ATTRIBUTE Attributes[4]; } PS_ATTRIBUTE_LIST;
typedef struct { UNICODE_STRING DosPath; HANDLE Handle; } CURDIR;
typedef struct { UNICODE_STRING ImagePathName; } RTL_USER_PROCESS_PARAMETERS;
typedef struct { long long CreationTime, LastAccessTime, LastWriteTime, ChangeTime; ULONG FileAttributes; }
    FILE_BASIC_INFORMATION;

#define STATUS_SUCCESS 0
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)0xc000003a)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xc0000022)
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_ARCHIVE 0x20
#define PS_ATTRIBUTE_IMAGE_NAME 0x20005
#define PS_ATTRIBUTE_CLIENT_ID 0x10003
#define OBJ_CASE_INSENSITIVE 0x40
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define InitializeObjectAttributes(p, n, a, r, s) \
    ((p)->Length = sizeof(*(p)), (p)->RootDirectory = (r), (p)->ObjectName = (n), (p)->Attributes = (a), \
     (p)->SecurityDescriptor = (s), (p)->SecurityQualityOfService = 0)
#define MESSAGE(...) (messages++, printf(__VA_ARGS__))
#define debugstr_us(s) "(name)"

static int messages, lookups;
static const char *root;

/* Wine's attribute query: \??\Z:\a\b maps to <root>/a/b. */
static NTSTATUS NtQueryAttributesFile( const OBJECT_ATTRIBUTES *attr, FILE_BASIC_INFORMATION *info )
{
    const UNICODE_STRING *name = attr->ObjectName;
    char path[1024], parent[1024], *slash;
    size_t i, n = strlen( root ), len = name->Length / sizeof(WCHAR);
    struct stat st;

    lookups++;
    assert( attr->Attributes == OBJ_CASE_INSENSITIVE );
    assert( len > 6 && name->Buffer[4] == 'Z' && name->Buffer[5] == ':' );
    memcpy( path, root, n );
    for (i = 6; i < len; i++) path[n++] = name->Buffer[i] == '\\' ? '/' : (char)name->Buffer[i];
    path[n] = 0;
    if (strstr( path, "locked" )) return STATUS_ACCESS_DENIED;
    memset( info, 0, sizeof(*info) );
    if (!stat( path, &st ))
    {
        info->FileAttributes = S_ISDIR( st.st_mode ) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
        return STATUS_SUCCESS;
    }
    strcpy( parent, path );
    slash = strrchr( parent, '/' );
    *slash = 0;
    return stat( parent, &st ) ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
}

#ifdef CONTROL
static NTSTATUS ps5_find_image( const RTL_USER_PROCESS_PARAMETERS *params, PS_ATTRIBUTE_LIST *ps_attr )
{
    return STATUS_SUCCESS;
}
#else
/*CODE*/
#endif

static WCHAR *wide( const char *s, UNICODE_STRING *str )
{
    size_t i, n = strlen( s );
    WCHAR *w = malloc( (n + 1) * sizeof(WCHAR) );
    for (i = 0; i <= n; i++) w[i] = (unsigned char)s[i];
    str->Buffer = w;
    str->Length = n * sizeof(WCHAR);
    str->MaximumLength = (n + 1) * sizeof(WCHAR);
    return w;
}

/* Start a program the way kernelbase names it: a DOS image path and an NT
 * image name attribute after the client id. */
static NTSTATUS start( const char *dos, const char *nt, int with_name )
{
    RTL_USER_PROCESS_PARAMETERS params;
    PS_ATTRIBUTE_LIST list;
    UNICODE_STRING name;
    NTSTATUS status;
    int count = 1;

    wide( dos, &params.ImagePathName );
    memset( &list, 0, sizeof(list) );
    list.Attributes[0].Attribute = PS_ATTRIBUTE_CLIENT_ID;
    if (with_name)
    {
        wide( nt, &name );
        list.Attributes[1].Attribute = PS_ATTRIBUTE_IMAGE_NAME;
        list.Attributes[1].Size = name.Length;
        list.Attributes[1].ValuePtr = name.Buffer;
        count = 2;
    }
    list.TotalLength = sizeof(list.TotalLength) + count * sizeof(PS_ATTRIBUTE);
    status = ps5_find_image( &params, &list );
    free( params.ImagePathName.Buffer );
    if (with_name) free( name.Buffer );
    return status;
}

int main( int argc, char **argv )
{
    int before;

    root = argv[1];
    /* The game folder has BOS.exe and no reg32.exe. */
    assert( start( "Z:\\game\\BOS.exe", "\\??\\Z:\\game\\BOS.exe", 1 ) == STATUS_SUCCESS );
    before = messages;
    assert( start( "Z:\\game\\reg32.exe", "\\??\\Z:\\game\\reg32.exe", 1 ) == STATUS_OBJECT_NAME_NOT_FOUND );
    assert( messages == before + 1 );
    assert( start( "Z:\\nowhere\\setup.exe", "\\??\\Z:\\nowhere\\setup.exe", 1 ) == STATUS_OBJECT_PATH_NOT_FOUND );
    /* A folder named like a program, and any other failed lookup, fail too. */
    assert( start( "Z:\\game\\helper.exe", "\\??\\Z:\\game\\helper.exe", 1 ) == STATUS_ACCESS_DENIED );
    before = messages;
    assert( start( "Z:\\locked\\tool.exe", "\\??\\Z:\\locked\\tool.exe", 1 ) == STATUS_ACCESS_DENIED );
    assert( messages == before + 1 );
    /* Programs under C:\windows are Wine's builtins: no lookup, any spelling. */
    before = lookups;
    assert( start( "C:\\windows\\system32\\wineboot.exe", "\\??\\C:\\windows\\system32\\wineboot.exe", 1 ) == STATUS_SUCCESS );
    assert( start( "c:\\WINDOWS\\rundll32.exe", "\\??\\c:\\WINDOWS\\rundll32.exe", 1 ) == STATUS_SUCCESS );
    assert( lookups == before );
    /* Without an image name nothing is looked up, as before. */
    assert( start( "Z:\\game\\reg32.exe", NULL, 0 ) == STATUS_SUCCESS );
    assert( lookups == before );
    printf( "missing-program verdict=pass\n" );
    return 0;
}
'''


def build_and_run(folder, code, defines):
    name = "harness" + "".join("-" + d.lower() for d in defines)
    (folder / f"{name}.c").write_text(HARNESS.replace("/*CODE*/", code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    command += ["-std=gnu11", "-Wall", "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare"]
    command += [f"-D{d}" for d in defines]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    return subprocess.run([str(folder / name), str(folder / "drive")], capture_output=True, text=True)


def main():
    source = new_side(PATCH.read_text(), PROCESS_C)
    code = function(source, "static NTSTATUS ps5_find_image(")
    # NtCreateUserProcess looks for the program before the chain and the
    # refused note, and fails with the lookup's status.
    block = source[source.index("#ifdef __PROSPERO__\n    /* A PS5 title is a single process"):]
    block = block[:block.index('TRACE( "process creation is not supported on PS5\\n" );')]
    find = block.index("if ((status = ps5_find_image( params, ps_attr ))) return status;")
    assert find < block.index("ps5_exec_chain( process_handle_ptr"), block
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        (folder / "drive/game").mkdir(parents=True)
        (folder / "drive/game/BOS.exe").write_bytes(b"MZ")
        (folder / "drive/game/helper.exe").mkdir()
        done = build_and_run(folder, code, [])
        assert done.returncode == 0 and "verdict=pass" in done.stdout, done.stdout + done.stderr
        # The control: before 1056 nothing was looked up, so reg32.exe "started".
        control = build_and_run(folder, code, ["CONTROL"])
        assert control.returncode != 0, control.stdout
    print("wine missing program passed: a program that isn't there fails with STATUS_OBJECT_NAME_NOT_FOUND "
          "(STATUS_OBJECT_PATH_NOT_FOUND for a missing folder) before the exec chain, a folder named like one "
          "STATUS_ACCESS_DENIED, other lookup failures their status; C:\\windows programs "
          "and starts without an image name are not looked up; the control without 1056 starts reg32.exe")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
