#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""A PS5 title's hosted driver threads skip thread attach (Wine patch 0985) but get a TLS block (patch 1066).

They run in the game's process, so a hook the game set on an ntdll call runs on them: Chromium's NtMapViewOfSection
hook reads its thread_local data when a driver maps its image, and a thread with no TLS block faulted at address 0x8.
The behaviour was checked on the console with an NW.js game in keyboard mode, where nsiproxy is the only hosted
driver and maps its image after the game has set the hook."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCHES = ROOT / "wine/patches"
SKIP = "0985-ntdll-ps5-start-hosted-drivers-without-thread-attach.patch"
TLS = "1066-ntdll-ps5-give-hosted-driver-threads-a-tls-block.patch"


def new_side(name, path):
    """The patched file's lines one patch shows, context and added, in order."""
    for diff in (PATCHES / name).read_text().split("diff --git ")[1:]:
        if diff.splitlines()[0].split(" b/", 1)[1] == path:
            return "\n".join(line[1:] for line in diff.splitlines()
                             if line[:1] in (" ", "+") and not line.startswith("+++"))
    raise AssertionError(f"{name} does not change {path}")


def hosted_branch(text):
    """The block loader_init runs for a hosted driver thread: from marking it to the general skip below it."""
    start = text.index('TRACE( "hosted driver thread %04lx: no thread attach\\n", GetCurrentThreadId() );')
    end = text.index("if (NtCurrentTeb()->SkipThreadAttach)", start + 1)
    return text[start:end]


def main():
    patches = sorted(p.name for p in PATCHES.glob("*.patch"))
    assert SKIP in patches, SKIP
    assert TLS in patches, "hosted driver threads get no TLS block: Chromium's hooks fault on them"
    # It comes after the patch whose lines it changes.
    assert patches.index(TLS) > patches.index(SKIP)

    branch = hosted_branch(new_side(TLS, "dlls/ntdll/loader.c"))
    # Marked to skip thread attach first, then given its TLS block, before the skip returns from loader_init.
    assert branch.index("SkipThreadAttach = 1;") < branch.index("alloc_thread_tls()"), branch
    # Only a thread whose block can't be made ends, and it lets go of the loader lock first, or the game's other
    # threads would wait for it forever.
    failed = branch[branch.index("if ((status = alloc_thread_tls()) != STATUS_SUCCESS)"):]
    assert failed.index("RtlLeaveCriticalSection( &loader_section );") < failed.index(
        "NtTerminateThread( GetCurrentThread(), status );"), failed
    # Still no module code for it: no DLL_THREAD_ATTACH, no TLS callback.
    assert "thread_attach()" not in branch and "call_tls_callbacks" not in branch, branch
    # The block 0985 added is the one this patch extends.
    assert "SkipThreadAttach = 1;" in hosted_branch(new_side(SKIP, "dlls/ntdll/loader.c"))
    print("hosted driver TLS: ok")


if __name__ == "__main__":
    main()
