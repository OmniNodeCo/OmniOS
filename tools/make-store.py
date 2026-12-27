#!/usr/bin/env python3
"""
OmniOS App Store packages.

Packs the apps the App Store offers - the ones that are not part of the
OmniOS image itself (Task Manager, Clock, Calendar and the games) - into
sealed .omni files with native code in a BIN chunk (see os/gui/omnipkg.h).
Every release publishes them on GitHub next to the ISO:

    https://github.com/<owner>/<repo>/releases/latest/download/<id>.omni

The App Store downloads <id>.omni from there when the user clicks Get
(os/apps/store.c); /etc/omnios-store.conf in the image says where
(OMNI_STORE_URL / OMNI_STORE_CONF override it).

Usage: tools/make-store.py
Environment: STORE_OUT (default build/out/store), OS_BIN (default
build/install/os/bin).
"""
import os
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
OS_BIN = os.path.abspath(os.environ.get("OS_BIN", os.path.join(REPO, "build", "install", "os", "bin")))
OUT = os.path.abspath(os.environ.get("STORE_OUT", os.path.join(REPO, "build", "out", "store")))

# id, binary, name, icon, colour, author, version, category, description
# (the same listing as os/gui/catalog.c; the file name is <id>.omni)
APPS = [
    ("taskmgr", "omnios-taskmgr", "Task Manager", "T", "#14b8a6", "OmniOS Team",
     "2.2.0", "Utilities", "See what's running, CPU and memory, and end tasks."),
    ("clock", "omnios-clock", "Clock", "C", "#6366f1", "Omni Labs",
     "1.8.0", "Utilities", "A big digital clock with today's date."),
    ("calendar", "omnios-calendar", "Calendar", "D", "#ef4444", "Omni Labs",
     "1.7.2", "Productivity", "Browse the months; today is always highlighted."),
    ("snake", "omnios-snake", "Snake", "S", "#22c55e", "Omni Games",
     "2.0.0", "Games", "The classic: eat, grow, and don't bite your tail."),
    ("mines", "omnios-mines", "Minesweeper", "*", "#64748b", "Omni Games",
     "2.3.1", "Games", "Clear the field without setting off a mine."),
    ("2048", "omnios-2048", "2048", "2", "#edc22e", "Omni Games",
     "1.5.0", "Games", "Slide the tiles, merge the numbers, reach 2048."),
    ("tictactoe", "omnios-tictactoe", "Tic-Tac-Toe", "X", "#ec4899", "Omni Games",
     "1.2.1", "Games", "Three in a row, against the computer or a friend."),
]


def main():
    runner = os.path.join(OS_BIN, "omx")
    if not os.path.exists(runner):
        print("make-store: WARN: %s not built yet: no store packages." % runner,
              file=sys.stderr)
        return 0
    os.makedirs(OUT, exist_ok=True)
    packed = failed = 0
    for aid, binary, name, icon, color, author, version, category, desc in APPS:
        src = os.path.join(OS_BIN, binary)
        if not os.path.exists(src):
            print("make-store: WARN: %s not built: skipping %s.omni" % (src, aid),
                  file=sys.stderr)
            continue
        out = os.path.join(OUT, aid + ".omni")
        cmd = [runner, "pack", src, "-o", out,
               "--name", name, "--icon", icon, "--color", color,
               "--version", version, "--author", author,
               "--description", desc, "--category", category]
        try:
            subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, timeout=60)
        except (OSError, subprocess.SubprocessError) as e:
            print("make-store: WARN: couldn't pack %s: %s" % (aid, e),
                  file=sys.stderr)
            failed += 1
            continue
        packed += 1
    print("make-store: packed %d app%s into %s"
          % (packed, "" if packed == 1 else "s", OUT))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
