#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""A reservation at a fixed address between the host's address space limit
and Windows' (4-8 TiB, where an early mimalloc puts its segments) succeeds,
aligned like the address asked for, and commits and takes writes
(wine/patches/1058); a commit outside any reservation, and a reservation whose
size wraps the address space, still fail.

Needs the host Wine from tools/build_host_wine.sh (PROSPERO_HOST_WINE, default
.deps/wine-host/install/usr/bin/wine) and x86_64-w64-mingw32-gcc; without either
the check is skipped with a message. The PC passes without the patch too: its
address space covers the address, so the program is the console's check: run
there with the argument "moved", it fails without the patch."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests" / "wine_beyond_host_reserve.c"


def main() -> int:
    wine = os.environ.get("PROSPERO_HOST_WINE", str(ROOT / ".deps/wine-host/install/usr/bin/wine"))
    compiler = shutil.which("x86_64-w64-mingw32-gcc")
    if not os.access(wine, os.X_OK) or not compiler:
        print("wine beyond host reserve skipped: needs the host Wine and x86_64-w64-mingw32-gcc")
        return 0
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "wine_beyond_host_reserve.exe"
        subprocess.run([compiler, "-O1", "-o", str(exe), str(SOURCE)], check=True)
        env = dict(os.environ, WINEPREFIX=str(Path(directory) / "pfx"), WINEDEBUG="-all",
                   WINEDLLOVERRIDES="winemenubuilder.exe=d")
        done = subprocess.run([wine, str(exe)], capture_output=True, text=True, env=env)
        assert done.returncode == 0, f"{done.stdout}{done.stderr}"
        assert "beyond-reserve verdict=pass" in done.stdout, done.stdout
    print("wine beyond host reserve passed: a reservation at 5 TiB commits and takes writes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
