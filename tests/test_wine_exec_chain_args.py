#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Patch 1078: split unquoted exec-chain command lines past spaces.

CreateProcessW(NULL, L"C:\\Program Files (x86)\\...\\game.exe -arg") leaves
the executable path unquoted. Patch 0994 split at the first space or tab,
truncating the program name at "C:\\Program" and turning the rest of the path
into arguments. Patch 1078 matches the start of an unquoted CommandLine
against the resolved ImagePathName (or its file name) with case-insensitive
comparison and '/' treated as '\\', requiring a space, tab or end-of-string
boundary, before falling back to the first space or tab.

The helper functions run here as written in the patch, compiled with counted
UTF-16 strings that carry no terminating NUL."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine/patches/1078-ntdll-ps5-split-unquoted-exec-chain-command-line.patch"


def new_side(text, path):
    """The new side of every hunk that changes path, in order."""
    diff = text.split("diff --git a/" + path + " ", 1)[1].split("\ndiff --git ", 1)[0]
    lines = []
    for hunk in diff.split("\n@@")[1:]:
        lines += [x[1:] for x in hunk.splitlines()[1:] if x.startswith((" ", "+")) or x == ""]
    return "\n".join(lines)


source = new_side(PATCH.read_text(), "dlls/ntdll/unix/process.c")
start = source.index("static BOOL ps5_chain_sep_match(")
end = source.index("\n}\n\nstatic NTSTATUS ps5_exec_chain(", start) + 3
CHECK = source[start:end]

assert "i = ps5_chain_skip_program( args, args_len, image, image_len );" in source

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

/*CHECK*/

static void to_counted(const char *src, WCHAR *dst, DWORD *len_out)
{
    DWORD len = (DWORD)strlen(src), i;
    for (i = 0; i < len; i++) dst[i] = (unsigned char)src[i];
    dst[len] = 'x';  /* non-NUL guard character */
    *len_out = len;
}

static void expect_args(const char *cmdline, const char *image, const char *expected)
{
    WCHAR cmd_buf[512], img_buf[512];
    DWORD cmd_len = 0, img_len = 0, off, exp_len = (DWORD)strlen(expected), i;

    to_counted(cmdline, cmd_buf, &cmd_len);
    to_counted(image, img_buf, &img_len);
    off = ps5_chain_skip_program(cmd_buf, cmd_len, img_buf, img_len);
    assert(off <= cmd_len);
    assert(cmd_len - off == exp_len);
    for (i = 0; i < exp_len; i++)
        assert(cmd_buf[off + i] == (unsigned char)expected[i]);
}

int main(void)
{
    /* Unquoted path containing spaces (e.g., GameMaker game_change). */
    expect_args(
        "C:\\Program Files (x86)\\Steam\\steamapps\\common\\DELTARUNE\\DELTARUNE.exe -game data.win launcher switch_-1 returning_0",
        "C:\\Program Files (x86)\\Steam\\steamapps\\common\\DELTARUNE\\DELTARUNE.exe",
        "-game data.win launcher switch_-1 returning_0");

    /* Unquoted path with no arguments. */
    expect_args(
        "C:\\Program Files (x86)\\Game\\app.exe",
        "C:\\Program Files (x86)\\Game\\app.exe",
        "");

    /* Case-insensitive match and slash normalization, tab separator. */
    expect_args(
        "c:/program files/my game/App.EXE\t--flag \"a b\"",
        "C:\\Program Files\\My Game\\app.exe",
        "--flag \"a b\"");

    /* Unquoted basename with spaces. */
    expect_args(
        "My Game.exe  -windowed",
        "Z:\\Games\\My Game.exe",
        "-windowed");

    /* Boundary check: .exe.bak must not match .exe. */
    expect_args(
        "C:\\Program Files\\Game\\app.exe.bak -x",
        "C:\\Program Files\\Game\\app.exe",
        "Files\\Game\\app.exe.bak -x");

    /* Quoted path with spaces keeps the quote rule. */
    expect_args(
        "\"C:\\Program Files (x86)\\Game\\app.exe\"   -game data.win",
        "C:\\Program Files (x86)\\Game\\app.exe",
        "-game data.win");

    /* Fallback for unrelated command line without spaces in first word. */
    expect_args(
        "other.exe -a -b",
        "C:\\Games\\app.exe",
        "-a -b");

    /* Empty and NULL command line. */
    expect_args("", "C:\\Games\\app.exe", "");
    assert(ps5_chain_skip_program(NULL, 0, NULL, 0) == 0);

    puts("exec chain command-line splitting passed");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source_path, exe = Path(directory) / "exec_args.c", Path(directory) / "exec_args"
    source_path.write_text(HARNESS.replace("/*CHECK*/", CHECK))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    command += ["-std=gnu11", "-Wall", "-Werror"]
    subprocess.run(command + [str(source_path), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
