# OmniOS — a lightweight OS built from scratch

OmniOS is now a **from-scratch, lightweight desktop operating system**. It is
not a Debian/KDE remaster and not based on any prebuilt distribution: the
kernel, C library, userspace, and graphical desktop are all compiled from
source inside this repository.

> This rewrite replaces the earlier KDE/live-build Debian project. The old
> `auto/`, `config/`, `ci/`, `packaging/`, and `scripts/` trees and their CI
> workflows are removed. `version.txt` remains the single version source.

## What it is

| Layer | From source | Notes |
| --- | --- | --- |
| Kernel | Linux `v6.12`, source in this repository (`os/kernel/src`, from `torvalds/linux`) | x86_64, monolithic, bootable via EFI stub |
| C library | musl `1.2.6` | static userspace, no glibc |
| Core tools | BusyBox `1.36.1` | static, ash shell, ~75 applets |
| GUI | OmniOS desktop (written from scratch, `os/gui`) | Windows 11-style desktop on the Linux framebuffer: a compositing window manager with a **glass** look (frosted, see-through windows, title bars, Start and taskbar), centred taskbar, Start menu with search, Quick Settings, desktop icons, App Store and bundled apps; anti-aliased TrueType text (Selawik, built from its sources) and twelve painted wallpapers. |
| Apps | written from scratch (`os/apps`) | a web browser with its own HTML engine; **OmniOS apps** (`.omni` files: OmniScript programs with their icon and files, run by the kernel like any program) and OmniOS Code to write them; OmniOS Defender (antivirus); Settings, File Manager, Terminal and more. |
| Build tools | `bc` (gavinhoward), `musl-gcc`, `pycdlib`, flex+bison | only what the build itself needs |

Everything boots from an **embedded initramfs** built into the kernel, so a
single static kernel image carries the entire OS. The root filesystem is
assembled by `tools/make-rootfs.py` and wired into the kernel via
`CONFIG_INITRAMFS_SOURCE`.

## Why this shape

The build host for this project is intentionally minimal and network-filtered:

- reachable: `github.com` (git protocol), PyPI
- blocked: Debian/apt mirrors, `kernel.org` tarballs, Docker registries,
  `raw.githubusercontent.com`/`codeload` release assets, and most other hosts

So every dependency is fetched with `git clone` from GitHub, and the kernel is
configured with its own `conf`/`olddefconfig` (flex+bison are required build
deps; Linux 6.12 Kconfig uses the `modules` keyword, which the Python
`kconfiglib` library cannot parse).

## Layout

```
version.txt                        canonical version (single source of truth)
Makefile                           `make help` — thin wrapper over scripts/build.sh
scripts/build.sh                   build orchestrator, one stage per arg
os/                                from-scratch OmniOS source (init, libs, GUI)
  kernel/                          PID 1 init (ominit) + mount/device helpers
    src/                           the Linux v6.12 source with OmniOS's edits (see below)
  lib/                             framebuffer, rasterizer, text canvas, input
  gui/                             desktop shell, window manager, protocol, client
  apps/                            terminal, files, calc, editor, sysinfo, about, App Store, clock, snake
  vendor/                          vendored public-domain stb_image + font8x8
tools/config/override.config       project kernel options (merged over defconfig)
tools/make-rootfs.py               assembles build/rootfs (the OS itself)
tools/make-iso.py                  assembles the hybrid BIOS+UEFI ISO + .vmx
tools/make-fat.py                  pure-Python FAT image builder for the EFI System Partition
tools/boot-test.py                 boots the ISO in QEMU/KVM, times it, screenshots (CI)
tools/check-isa.py                 checks that everything is built for the x86-64 baseline
tools/config/busybox.config        BusyBox build config
.github/workflows/build.yml        CI: builds kernel + ISO (ccache + prebuilt-userspace caches), boot test
.github/workflows/release.yml      publishes the ISO as a GitHub release
.github/workflows/ci.yml           static checks (py_compile, shellcheck, C syntax)
src/                               musl, BusyBox, bc checkouts (git-cloned; not committed)
build/                             build artifacts (not committed)
```

## The OS files

The runtime system is assembled by `tools/make-rootfs.py` into an initramfs
(`build/rootfs`); the kernel's `CONFIG_INITRAMFS_SOURCE` points at that tree
so the whole OS is compiled into the single static `bzImage`:

```
/init, /sbin/init        -> /usr/bin/ominit, the from-scratch PID 1: mounts
                         /proc, /sys, /dev, starts the desktop, the network
                         and OmniOS Update, reaps orphans
/usr/bin/omnios-desktop  the desktop shell (owns the framebuffer)
/usr/bin/omnios-*        the apps and OmniOS Update
/etc/init.d/network      DHCP on every wired adapter (BusyBox udhcpc)
/bin/*                   BusyBox: ash (the Terminal's shell), wget, tools
/etc/profile             the Terminal's shell environment
```

## The OS source tree (`os/`)

The actual OmniOS operating-system code is plain C, built statically against
musl, and lives in `os/`:

- **`os/kernel/`** — `ominit` the PID-1 init (mounts proc/sysfs/devtmpfs,
  seeds /dev with mdev, starts the login shell, the desktop, the network
  (DHCP) and OmniOS Update, reaps orphans, honours shutdown signals, and
  restarts straight into a downloaded update) and `ommount` its mount/device
  helpers.
- **`os/lib/`** — `osfb` framebuffer access, `raster` the 2-D software
  rasterizer, `canvas` the 8×8-font text layer, `input`/`devinput` keyboard
  and mouse decoding (evdev, PS/2 and tty), `gfx` the stb_image wrapper,
  `sha256` (updates, `.omni` seals, Defender's signatures).
- **`os/gui/`** — `wm` the window manager/display server with Z-ordering,
  drag/move/resize and close-button chrome; `protocol` a line-based window
  protocol over a UNIX socket; `client` the app-side library that connects
  to the shell; `shell` the Windows 11-like desktop and its compositor
  (below), which builds each frame in RAM and copies only
  the changed 16-pixel blocks to the framebuffer, with the mouse cursor as
  a separate sprite; `theme` the drawing toolkit behind the look
  (generated wallpaper, rounded corners, shadows, the glass material and
  its cache, gradients and app icons); `omnipkg` the reader for `.omni`
  apps (Start, File Manager, Defender); `font` TrueType text (stb_truetype, glyphs cached per
  size and quarter-pixel position); `scenes` the painted wallpapers;
  `icons` the vector pictograms for every app and Settings page; `catalog` the app catalog behind the Start menu and the App Store;
  `settings` the user's settings file (wallpaper, accent colour, clock and
  date, time zone, taskbar, desktop icons, notifications, automatic lock,
  updates, sign-in); `account` the
  sign-in account and its password (`/etc/shadow`); `updstat` the OmniOS
  Update status shared by the updater, Settings and the desktop; `netinfo`
  the network status (address, gateway, DNS, traffic) for the taskbar and
  Settings; `desktop` the `omnios-desktop` executable.
- **`os/apps/`** — bundled applications each running as its own client
  process: `omnios-term` (a real shell on a pseudo-terminal, shown through
  the VT100-subset emulator in `vt.c`), `omnios-files`, `omnios-calc`,
  `omnios-edit`, `omnios-sysinfo`, `omnios-about`, `omnios-settings` (the
  Windows 11-style Settings app: System, Network & internet,
  Personalization, Apps, Accounts, Time & language, Notifications, OmniOS
  Update), and `omnios-store`, the App Store with a featured app, category
  browsing, search, app pages (publisher, version, rating, size) and
  install/remove progress. It installs and removes apps from the Start
  menu — including the ones that
  only come from the store: `omnios-clock`, `omnios-snake`,
  `omnios-taskmgr` (Task Manager), `omnios-calendar`, `omnios-mines`
  (Minesweeper), `omnios-2048` and `omnios-tictactoe`. The installed set
  lives in `/var/lib/omnios/installed-apps`. `omnios-update` is OmniOS
  Update (below); it has no window of its own. `omnios-browser` (with its
  HTML engine `html.c`), `omni` (`omx.c`) and `omnios-code` (OmniOS apps,
  with the OmniScript engine `oms.c`) and `omnios-defender` are described
  below.
- **`os/examples/`** — OmniScript example programs, installed in
  `/usr/share/omnios/examples`; Paint, Bouncing Balls and Glass Clock are
  also built into the `.omni` apps OmniOS comes with
  (`/usr/share/omnios/apps`).

The GUI model mirrors a real desktop: one display server owns /dev/fb0, and
every application is a separate process that draws into its window over the
socket, receiving keyboard/mouse focus from the server.

The desktop follows Windows 11:

- **Taskbar**: Start, Search and pinned apps (File Manager, Browser,
  Terminal, App Store, Settings) centred, or on the left (Settings > Personalization);
  other open apps join them. A dash marks open apps, a longer accent dash
  the focused one; an app's windows share one icon (click cycles through
  them), and a right-click offers a new window or **Close window**. The
  tray has OmniOS Update (Settings > Notifications), the network icon
  (Quick Settings) and the clock (calendar; seconds and date are options
  in Settings > Time & language).
- **Start**: type to search apps, Settings pages and App Store apps; a
  pinned grid of the installed apps; **Recommended** (update status,
  network, more apps, personalize); the account (settings, lock) and power
  (Lock, Restart or **Update and restart**, Shut down).
- **Quick Settings**: Ethernet, automatic updates, 24-hour clock, desktop
  icons, centred taskbar, next wallpaper; the IP address and update
  status; lock, Settings and power.
- **Desktop icons** (This PC, Terminal, App Store, Settings): double-click
  or Enter opens them; right-click the desktop for Personalize, Display
  settings and Open in Terminal.
- **Sign-in and lock screens**: the account at the bottom left, network and
  power (Restart, Shut down) at the bottom right.
- **Keys**: Windows opens Start; Windows + L locks, + A Quick Settings,
  + N calendar, + I Settings, + E File Manager, + D shows the desktop,
  + S search, + X quick links.

### Glass

Windows, Start, Quick Settings, menus, notifications and the taskbar are
**glass**: what is behind them — the wallpaper and the windows underneath —
shows through, blurred (a two-pass box blur), its colours made a little
richer, with a tint, a fine grain against banding, a sheen along the top
and a light rim at the edges. Title bars are glass on every window; apps
can make their whole window glass (`GLASS` in the window protocol), and
then their see-through pixels show the frosted desktop: Settings, File
Manager, Terminal (dark glass), Calculator, Clock, Task Manager, Calendar,
App Store, System Info and About do, and so can OmniOS apps
(`#! glass: light` or `dark`). Frosting is the costly part, so the
compositor keeps each window's glass and does it again only when what is
behind the window has changed (it hashes the backdrop). Settings >
Personalization > **Transparency effects** turns it all solid.

For apps: colours sent with `OMNI_SEE(rgb, alpha)` (`os/gui/client.h`) are
see-through in a glass window; `CLEAR`, `FILL`, `RECT` and `GRAD` set
pixels to the colour, while `RFILL`, text and icons go on top. `BLITA`
copies pixels with their alpha; `APPICON`/`WICON` give a window its own
icon for the title bar and the taskbar.

### Text and wallpapers

The desktop and its apps draw text with **Selawik**, Microsoft's
open-source font with the metrics of Segoe UI (SIL Open Font License),
compiled from its sources with fontmake (`tools/fonts/build-selawik.sh`)
into `os/vendor/fonts/selawik` and rendered anti-aliased by `os/gui/font.c`
(stb_truetype). Apps get it through the window protocol (`TEXT2`, `TEXTT`,
and `FTEXT` for any size, weight and alignment); the Terminal keeps its
monospace grid. Without the font files everything falls back to the 8×8
bitmap font.

Twelve wallpapers, all computed rather than stored as pictures (Settings >
Personalization shows them as previews): Bloom and five colourways of it,
and six painted scenes in `os/gui/scenes.c` — Dunes, Peaks, Night, Lagoon,
Prism and Bokeh — each drawn in 4–35 ms at 1280×800.

`tools/shot/run.sh` takes screenshots of the real desktop and apps without
a screen (the desktop runs against a frame buffer in memory), for working
on the look without a VM: `tools/shot/run.sh unlock menu shot:start.ppm`.

## Browser

`omnios-browser` is a web browser written from scratch: tabs, an address
bar that also searches (DuckDuckGo), back/forward/reload/home, a start page,
favorites (Ctrl+D), forms (GET and POST), images (PNG, JPEG, GIF, BMP),
downloads to `~/Downloads` (checked by OmniOS Defender) and link previews
on hover. Its engine (`os/apps/html.c`) is a forgiving tokenizer and a
one-pass layout: headings, paragraphs, lists, quotes, code, tables with
aligned columns, links and form fields, drawn with the TrueType fonts.

There is no JavaScript and no CSS, so pages look like their plain
versions: articles, search results and news read well (Wikipedia, Hacker
News, text.npr.org, lite.cnn.com); web apps don't work. Pages come through
BusyBox `wget`, which doesn't check TLS certificates: the address bar's
lock means encrypted, not verified. `omnios-browser --dump URL` prints a
page as text.

## OmniOS apps (`.omni`)

OmniOS runs its own kind of app, not ELF binaries, `.exe`, `.dmg` or `.rpm`
files: apps are written in **OmniScript** and built into **`.omni`** files.
One file is the whole app — its name, icon and colour, the program, any
pictures and files it carries, and a seal — and the kernel runs it like any
program: `./Paint.omni` in the Terminal, a double-click in File Manager, or
Start, which lists installed apps with their own icons.

```
#! name: Bouncing ball
#! icon: ball.png
#! color: #22c55e
#! description: A ball that bounces around a glass window
#! glass: dark
#! include: ball.png
window("Bouncing ball", 400, 300)
let x = 50
while true {
    clear()
    image("ball.png", x, 120, 48, 48)
    present()
    x = (x + 3) % 400
    let e = event(16)
    if e != nil and e.type == "close" { break }
}
```

- **The language** (`os/apps/oms.c`): numbers, text, lists `[1, 2]`, maps
  `{name: "Ada"}` (`m.name` or `m["name"]`), functions (`fn`), `let`,
  `if/elif/else`, `while`, `for x in list` and `for i in range(a, b, step)`,
  `break`, `continue`, `and/or/not`, `#` comments. Built in: `print`,
  `input`, `str`, `num`, `int`, `len`, `push`, `pop`, `insert`, `keys`,
  `values`, `has`, `del`, `join`, `split`, `upper`, `lower`, `trim`,
  `find`, `replace`, `slice`, `sort`, `range`, maths (`sqrt`, `sin`,
  `floor`, `random`, `randint`, `PI`...), `time`, `clock`, `date`,
  `sleep`, `exit`. It compiles to bytecode for its own virtual machine with
  a garbage collector.
- **Windows** need no permission: `window(title, w, h)`, `clear`
  (`clear(color, x, y, w, h)` for an area), `rect`, `box`, `rrect`,
  `circle`, `line`, `text` (TrueType), `textw`, `image` (PNG/JPEG, from
  your folders or carried by the app), `present`, and `event(ms)`, which
  returns a map such as `{type: "click", x: 10, y: 20}` or
  `{type: "key", name: "left"}`. `rgb(r, g, b, alpha)` makes see-through
  colours; with `#! glass: light` (or `dark`) the window is glass and
  `clear()`/`GLASS` is its frosted colour. `resource(name)` reads a file
  the app carries.
- **Permissions**: `read`/`write`/`append`/`exists`/`listdir`/`mkdir`/
  `remove` need `#! permissions: files` and only reach your folders, /tmp
  and drives; `fetch(url)` needs `network`; `run(command)` needs `system`.
  OmniOS asks you once per app.
- **The `.omni` format** (`os/gui/omnipkg.h`): a magic number
  (`89 'OMNI' 0d 0a 1a`), a version, then chunks — `META` (the manifest),
  `ICON` (a 48×48 picture), `CODE` (the bytecode), `FILE` (files the app
  carries) and `SEAL`, a SHA-256 over everything before it. The runner
  refuses an app whose seal doesn't match, checks the bytecode before it
  runs, and asks OmniOS Defender first. `ominit` registers the magic number
  with the kernel (binfmt_misc).
- **`omni`** (also `omx`): `omni run FILE`, `omni build SRC.oms` (makes
  `SRC.omni`; `--install` also adds it to Start), `omni check SRC.oms`,
  `omni info FILE.omni`, `omni install FILE.omni` (into `~/Apps`, which
  Start lists along with OmniOS's own `/usr/share/omnios/apps`),
  `omni remove NAME`, `omni list`. The older `.omx` executables still run,
  and `omni build SRC.oms -o NAME.omx` still makes one.
- **OmniOS Code** (`omnios-code`) is the editor for them: syntax colours,
  line numbers, auto-indent; Run (F5) shows the output and takes input,
  errors point at their line; **Build .omni** makes the app and adds it to
  Start. The examples in `os/examples` are copied to
  `~/Documents/Examples`.

## OmniOS Defender

`omnios-defender` is the antivirus. It finds threats by SHA-256 and by
byte patterns — the EICAR test file, fork bombs, disk wipers, `rm -rf /`,
reverse shells, crypto miners — and OmniOS apps whose seal is broken,
and moves them into quarantine (`/var/lib/omnios/defender/quarantine`,
locked), from where the app restores or deletes them. Real-time protection
watches Downloads, Desktop, Documents, Apps, the home folder and /tmp, and shows
an alert when it blocks something. The definitions are built in and update
every day from the latest release's `omnios-defs.txt`
(`tools/defender/omnios-defs.txt`). From the Terminal:
`omnios-defender --scan PATH`, `--quick`, `--full`, `--update`, `--list`,
`--restore ID`, `--delete ID`.

## Build (in order)

```bash
# 0. Build deps: distro packages (flex, bison, bc, …) + Python pycdlib (PyPI)
python3 -m pip install --user --break-system-packages pycdlib

# 1. everything, in order:
#    fetch -> toolchain -> musl -> busybox -> os -> rootfs -> kernel -> iso
scripts/build.sh full        # or: make full

# individual stages:
scripts/build.sh fetch       # git clone musl, busybox, bc (the kernel is in os/kernel/src)
scripts/build.sh toolchain   # bc + kernel UAPI headers into build/sysroot
scripts/build.sh musl        # musl libc into build/sysroot
scripts/build.sh userspace   # musl + busybox + the OmniOS core
scripts/build.sh os          # build the OmniOS core (init + desktop + apps)
scripts/build.sh rootfs      # assemble build/rootfs via tools/make-rootfs.py
scripts/build.sh kernel      # x86_64_defconfig + overrides + bzImage (initramfs)
scripts/build.sh iso         # build/out/OmniOS-<version>-amd64.iso (BIOS+UEFI)
scripts/build.sh clean       # remove build outputs
```

The ready-to-boot artifacts land in `build/out/`:

- `omnios-bzImage-<version>` — the static kernel; it is its own bootloader
  (EFI stub for UEFI, real-mode setup for BIOS).
- `OmniOS-<version>-amd64.iso` + `.sha256` — the bootable **hybrid ISO**
  (BIOS via ISOLINUX, UEFI via the EFI stub).
- `OmniOS-<version>-amd64.vmx` — a ready-to-run VMware machine definition
  that boots the ISO (see below).

### Booting

- **UEFI firmware**: the kernel is executed directly from
  `/EFI/BOOT/BOOTX64.EFI` (no bootloader).
- **BIOS firmware** (e.g. VMware "BIOS" mode): ISOLINUX loads
  `/boot/omnios-bzImage` per the Linux boot protocol. It needs
  `ldlinux.c32` beside `isolinux.bin` (Debian/Ubuntu: `syslinux-common`);
  `make-iso.py` refuses to build an ISO without it, since BIOS boots cannot
  work then (releases up to 2026.2.3 had this problem). The
  `"Operating system not found"` message appears only when the ISO lacks the
  ISOLINUX catalogue — i.e. when it was built without `xorriso`/`isolinux`.
- **VMware**: drop `OmniOS-<version>-amd64.iso` and the `.vmx` in the same
  folder and open the `.vmx`. It boots with UEFI firmware from a SATA
  CD-ROM, with a vmxnet3 network adapter, and logs the serial console to
  `omnios-serial.log`; set `firmware = "bios"` to boot legacy.
- **QEMU**: `qemu-system-x86_64 -cdrom OmniOS-<version>-amd64.iso` is
  enough (BIOS firmware, QEMU's default `qemu64` processor, 128 MB). Add
  `-m 1G` for room for apps, and hardware acceleration where the host has it
  (`-accel kvm` on Linux, `-accel whpx` on Windows, `-accel hvf` on an Intel
  Mac) to make it faster; `-bios` with OVMF boots it with UEFI.
- The kernel's command line is built in (`CONFIG_CMDLINE`, the same for
  both firmware types): the consoles, `quiet` (only errors while the
  kernel starts; OmniOS turns the log level back up once it runs) and
  `driver_async_probe` for the slowest drivers.

### Processor

OmniOS runs on any 64-bit x86 processor: everything is compiled for the
x86-64 baseline, which `scripts/build.sh` (`TARGET_CFLAGS`), `os/Makefile`
and the kernel's own Makefiles name explicitly (`-march=x86-64`). Without
it the compiler's default target applies, and GCC on GitHub's
`ubuntu-latest` (Ubuntu 26.04 with the amd64v3 packages) defaults to
x86-64-v3 (AVX2, BMI2): OmniOS 2026.3 and 2026.4 were built that way and
reset processors without those extensions, QEMU's default `qemu64`
included, right after the boot loader (nothing on the screen after
ISOLINUX's `Loading /boot/omnios-bzImage ... ok`). `tools/check-isa.py`
now stops a build that would do that again: it disassembles every program
in the image and the kernel's decompressor and EFI stub, and checks how
each kernel object was compiled. The boot test boots the ISO the way
plain QEMU does, too.

### Boot test

`tools/boot-test.py` boots the ISO in QEMU with KVM, on hardware close to
the VMware VM (UEFI firmware, CD-ROM, network adapter, PS/2 keyboard and
VMware mouse, 1 GB, 2 CPUs), and also the way plain QEMU boots it (no KVM,
the `qemu64` processor, 128 MB, one CPU; options after the variant, e.g.
`iso-bios+tcg+qemu64+m128+smp1`, or `vga-qxl` for another display
adapter), and times how long it takes until the desktop
(the lock screen) is on the screen. Then it presses a key, signs in, opens
Start and Quick Settings, with a screenshot of each. With
`omnios.serialshell` on the kernel command line OmniOS opens a root shell
on the serial port, through which the test reads the kernel log (initcall
times), checks the DHCP lease and looks for zombie processes.

The "Boot test (QEMU)" job in `build.yml` runs it after every build and
boots the latest release alternately on the same runner, for comparison
(runners differ too much between runs to compare separate runs). The
screenshots and logs are the `omnios-boot-test` artifact. A
`workflow_dispatch` with a `release` tag boot-tests that release instead.

Power-on to lock screen, 2026.2.3 against 2026.2.4, booted alternately on
one runner (QEMU/KVM; other runners came out within a few tenths of a
second of this):

| boot | 2026.2.3 | 2026.2.4 |
|---|---|---|
| UEFI, SATA CD-ROM, vmxnet3 (the `.vmx`) | 3.36 s | 2.63 s |
| UEFI, IDE CD-ROM, e1000 (older `.vmx` files) | 4.35 s | 3.35 s |
| BIOS (ISOLINUX) | did not start | 1.55 s |

Where it came from: the kernel no longer prints its ~700 boot messages
(`quiet`: 0.66 s), the kernel image went from 13.2 MB to 8.1 MB (zstd, the
initramfs not compressed twice, no Nano-X, none of the defconfig's unused
drivers), so firmware loads it sooner, and the slowest drivers probe on
the second CPU: kernel start to `/init` went from about 1.2 s to about
0.5 s, and `/init` to the desktop's first frame takes 0.06 s. With e1000
the kernel waits while the adapter's EEPROM is read bit by bit (0.37 s in
one run), one reason the `.vmx` now uses vmxnet3; a SATA CD-ROM also let
the firmware start the kernel 0.78 s sooner than an IDE one. The ISO is
27 MB (it was 77.6 MB, mostly a fixed 48 MB EFI System Partition image).
- **USB stick**: the CI-built ISO is hybrid, so
  `dd if=OmniOS-<version>-amd64.iso of=/dev/sdX bs=16M oflag=direct
  status=progress` yields a directly bootable drive on both firmware types.

The ISO is produced two ways, chosen automatically:

- **`xorriso` + `mtools` + `isolinux`** when available (the CI path) — builds
  a proper hybrid BIOS+UEFI El Torito image with a BIOS boot catalogue.
- **pure Python** otherwise (`pycdlib` + `tools/make-fat.py`) — a
  **UEFI-only** ISO on a minimal host with no ISO tooling beyond Python.

`tools/make-fat.py` builds a small FAT16 "superfloppy" EFI System Partition
(`/EFI/BOOT/BOOTX64.EFI`) without requiring `dosfstools`/`mtools`.

## OmniOS Update

Like Windows Update, OmniOS keeps itself up to date:

- At boot, `ominit` runs `/etc/init.d/network` (DHCP on every wired
  adapter; the generated `.vmx` has a NAT adapter) and `omnios-update
  daemon`, which checks a minute after the network comes up and then every
  6 hours.
- Each release publishes `omnios-update.txt` (version, file name, size,
  SHA-256) next to its ISO, together with the kernel image it names. That
  image is the whole OS, as the root file system is built into the kernel.
  The updater reads the feed from
  `https://github.com/<repo>/releases/latest/download/omnios-update.txt`
  (`/etc/omnios-update.conf`).
- With **Get updates automatically** on (Settings > OmniOS Update, the
  default), a newer release is downloaded in the background and checked
  against the size and SHA-256. Off, you get an "update available"
  notification and a **Download & install** button instead.
- **Pause updates** stops the automatic checks for a week at a time (up to
  five weeks); **Resume updates** checks straight away.
- The download is loaded with `kexec_file_load()` (`CONFIG_KEXEC_FILE`). A
  notification, an amber dot on the update icon in the taskbar and on the
  power button in Start (**Update and restart**) say it is ready;
  restarting boots straight into the
  new version (`reboot(RB_KEXEC)`) instead of going back through the
  firmware. The settings, installed apps, password and update history
  travel along in a small initramfs, so the new version starts where the old
  one left off.

Limits: OmniOS runs from RAM, so an installed update lasts until the
computer is switched off. After a cold start from the old ISO the updater
downloads it again (or use the new ISO). HTTPS goes through BusyBox `wget`,
whose TLS code does not validate certificates: the SHA-256 catches damaged
downloads, not an attacker who controls the network path.

BusyBox 1.36.1's TLS miscomputes P-256 keys on x86_64, and GitHub rejects
the handshake. `patches/busybox-tls-p256.patch` carries the two upstream
fixes (made after 1.36.1); `scripts/build.sh fetch` applies it.

`wget` uses BusyBox's own TLS code only (`FEATURE_WGET_OPENSSL` off in
`tools/config/busybox.config`). Its openssl helper first tries to run an
`openssl` program, and OmniOS has none: the failed attempt damaged `wget`,
which then crashed at the end of every HTTPS download. That is why
releases 2026.2.2 to 2026.2.4 cannot update themselves (every check
failed). Start 2026.2.5 or later from its ISO once; after that, updates
arrive by themselves. The boot test fails if `wget` crashes in the VM.

## Kernel source (`os/kernel/src`)

The Linux kernel's source is part of this repository: `os/kernel/src` is
Linux v6.12 as published in `torvalds/linux` (tag `v6.12`, commit
`adc218676eef`, "Linux 6.12"), copied in unchanged, plus OmniOS's edits
in later commits. Fixes to the kernel go straight into this tree; `git log
os/kernel/src` lists them. `scripts/build.sh` builds it out of tree, in
`build/linux` (`make -C os/kernel/src O=build/linux`), so building never
writes into the source; the kernel configuration is still
`x86_64_defconfig` + `tools/config/override.config`.

The edits so far, three minimal ones:

1. `arch/x86/Kconfig` — leave `HAVE_OBJTOOL` unselected: the build host has no
   libelf headers, so the in-kernel `objtool` cannot be compiled. Every
   objtool consumer is already guarded by `if HAVE_OBJTOOL` and falls back to
   its non-objtool path.
2. `include/linux/objtool.h` — define a no-op `VALIDATE_UNRET_BEGIN` for the
   `CONFIG_OBJTOOL=n` case (upstream only defines it under `CONFIG_OBJTOOL`,
   but `asm/unwind_hints.h` always references it).
3. `Makefile` — `headers_install` without `rsync` (unavailable), using
   `find | xargs cp --parents`.

## Status

- kernel: configures and compiles (native `olddefconfig` + flex/bison; the
  in-tree `bc` build is pinned at 7.1.0)
- musl, BusyBox (static) and the `os/` core all build
- root filesystem assembles completely
- ISO tooling produces a hybrid BIOS+UEFI image (CI) plus a VMware `.vmx`;
  a UEFI-only fallback exists on hosts without xorriso/isolinux

- boots to the desktop in QEMU/KVM on UEFI and BIOS firmware, signs in,
  opens Start and Quick Settings (the boot test, after every CI build)

Next: boot `OmniOS-<version>-amd64.iso` in VMware (UEFI, via the bundled
`.vmx`) and verify the desktop shell starts on the framebuffer, the network
comes up and OmniOS Update reaches GitHub.
