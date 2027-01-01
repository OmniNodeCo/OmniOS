#!/usr/bin/env python3
"""
OmniOS App Store packages.

Packs the apps the App Store offers - the ones that are not part of the
OmniOS image itself (Browser, OmniOS Code, Text Editor, Calculator, System
Info, Task Manager, Clock, Calendar and the games) - into sealed .omni
files with native code in a BIN chunk (see os/gui/omnipkg.h).

Everything lives in the repository's store/ folder: <id>.omni plus
apps.json, the catalog the App Store reads (with each app's icon as
base64 and its package URL). The App Store fetches those two files from
GitHub raw, so there is no separate download/store folder:

    store/apps.json
    store/<id>.omni

Usage: tools/make-store.py
Environment: STORE_OUT (default build/out/store), OS_BIN (default
build/install/os/bin), STORE_JSON (default REPO/store/apps.json).
"""
import os
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
OS_BIN = os.path.abspath(os.environ.get("OS_BIN", os.path.join(REPO, "build", "install", "os", "bin")))
OUT = os.path.abspath(os.environ.get("STORE_OUT", os.path.join(REPO, "build", "out", "store")))
STORE_JSON = os.path.abspath(os.environ.get("STORE_JSON", os.path.join(REPO, "store", "apps.json")))
STORE_DIR = os.path.join(REPO, "store")
RAW_BASE = "https://raw.githubusercontent.com/OmniNodeCo/OmniOS/dev/store"

# id, binary, name, icon, colour, author, version, category, description
# (the file name is <id>.omni; the listing is published in catalog.txt)
APPS = [
    ("browser", "omnios-browser", "Browser", "W", "#0ea5e9", "Omni Labs",
     "2.6.0", "Internet", "Browse the web: tabs, search, favorites and downloads."),
    ("code", "omnios-code", "OmniOS Code", "K", "#1e293b", "Omni Labs",
     "1.9.3", "Developer", "Write your own OmniOS programs, run them and build .omx apps."),
    ("edit", "omnios-edit", "Text Editor", "E", "#0ea5e9", "Omni Labs",
     "2.1.0", "Productivity", "Write and edit plain text."),
    ("calc", "omnios-calc", "Calculator", "+", "#10b981", "OmniOS Team",
     "3.0.4", "Utilities", "A four-function calculator."),
    ("sysinfo", "omnios-sysinfo", "System Info", "i", "#64748b", "OmniOS Team",
     "2.4.0", "Utilities", "Memory, uptime and CPU at a glance."),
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


def field(s):
    """One catalog field: tabs and line breaks would break the format."""
    return " ".join(str(s).replace("\t", " ").splitlines()).strip()


def icon_b64(path):
    """The ICON chunk (48 x 48 RGBA) of a packed .omni, base64-encoded."""
    import base64
    with open(path, "rb") as f:
        b = f.read()
    if b[:8] != b"\x89OMNI\r\n\x1a\n":
        return ""
    off = 12
    while off + 8 <= len(b):
        tag = b[off:off + 4]
        ln = int.from_bytes(b[off + 4:off + 8], "big")
        data = b[off + 8:off + 8 + ln]
        if tag == b"ICON":
            return base64.b64encode(data).decode("ascii")
        off += 8 + ln
    return ""


def main():
    runner = os.path.join(OS_BIN, "omx")
    if not os.path.exists(runner):
        print("make-store: WARN: %s not built yet: no store packages." % runner,
              file=sys.stderr)
        return 0
    os.makedirs(OUT, exist_ok=True)
    os.makedirs(STORE_DIR, exist_ok=True)
    packed = failed = 0
    listing = []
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
        # the package also lives in the repo, next to the catalog
        subprocess.run(["cp", "-f", out, os.path.join(STORE_DIR, aid + ".omni")],
                       check=False)
        listing.append({
            "id": aid,
            "name": name,
            "category": category,
            "author": author,
            "version": version,
            "glyph": icon,
            "color": color.lstrip("#"),
            "description": desc,
            "icon": icon_b64(out),
            "url": RAW_BASE + "/" + aid + ".omni",
        })
    catalog = os.path.join(OUT, "catalog.txt")
    if listing:
        with open(catalog, "w", encoding="utf-8", newline="\n") as f:
            f.write("# OmniOS App Store catalog: id, name, category, author, "
                    "version, glyph, colour, description\n")
            for row in listing:
                f.write("\t".join(str(row[k]) for k in
                                 ("id", "name", "category", "author", "version",
                                  "glyph", "color", "description")) + "\n")
    if listing:
        with open(STORE_JSON, "w", encoding="utf-8", newline="\n") as f:
            f.write("{\n  \"apps\": [\n")
            for i, row in enumerate(listing):
                f.write("    {\n")
                f.write('      "id": "%s",\n' % row["id"])
                f.write('      "name": "%s",\n' % row["name"].replace('"', '\\"'))
                f.write('      "category": "%s",\n' % row["category"].replace('"', '\\"'))
                f.write('      "author": "%s",\n' % row["author"].replace('"', '\\"'))
                f.write('      "version": "%s",\n' % row["version"])
                f.write('      "glyph": "%s",\n' % row["glyph"])
                f.write('      "color": "#%s",\n' % row["color"])
                f.write('      "description": "%s",\n'
                        % row["description"].replace('"', '\\"'))
                f.write('      "icon": "%s",\n' % row["icon"])
                f.write('      "url": "%s"\n' % row["url"])
                f.write("    }%s\n" % ("," if i < len(listing) - 1 else ""))
            f.write("  ]\n}\n")
    print("make-store: packed %d app%s into %s; wrote %s"
          % (packed, "" if packed == 1 else "s", OUT, STORE_JSON))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
