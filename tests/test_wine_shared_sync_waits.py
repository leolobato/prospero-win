#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise the headers behind a shared event's wait, as patches 0885, 1081 and
1082 leave them, without starting Wine: looking at the word for a moment, then
sleeping on the event's own cell. Speed on a console is not established here."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCHES = [ROOT / "wine/patches" / name for name in (
    "0885-server-ps5-shared-sync-word.patch",
    "1081-ntdll-ps5-look-at-a-shared-event-before-sleeping.patch",
    "1082-ntdll-server-ps5-sleep-on-a-shared-events-own-cell.patch")]


def headers(folder):
    for patch in PATCHES:
        for part in re.split(r"^(?=diff --git )", patch.read_text(), flags=re.M):
            name = re.search(r"^\+\+\+ b/include/wine/(ps5_sync_\w+\.h)$", part, re.M)
            if not name:
                continue
            lines = part[part.index("\n--- ") + 1:].splitlines(keepends=True)
            lines[0] = lines[0].replace("a/include/wine/", "")
            lines[1] = "+++ " + name[1] + "\n"
            subprocess.run(["patch", "-s", "-p0", "-d", str(folder)], input="".join(lines), text=True, check=True)


def main():
    with tempfile.TemporaryDirectory(prefix="pw-shared-sync-waits-") as temp:
        folder = Path(temp)
        headers(folder)
        for name in ("spin", "sleep"):
            command = shlex.split(os.environ.get("CC", "cc"))
            command += shlex.split(os.environ.get("CFLAGS", "-O2 -g -Wall -Wextra -Werror"))
            command += ["-std=gnu11", "-pthread", "-I", str(folder),
                        str(ROOT / f"tests/fixtures/wine_shared_sync_{name}.c"),
                        "-o", str(folder / name)]
            subprocess.run(command, check=True)
            subprocess.run([str(folder / name)], check=True, timeout=120)


if __name__ == "__main__":
    main()
