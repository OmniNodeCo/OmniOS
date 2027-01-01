# OmniOS — os/Makefile
#
# Builds the from-scratch OmniOS userspace core: the PID-1 init, the desktop
# shell (window manager + display server) and the bundled desktop apps.
#
# Compiler: the musl static cross toolchain built into build/sysroot by
# scripts/build.sh (stage "musl"). Override with CC=...
#
#   make -C os                build everything
#   make -C os install        copy binaries to build/install/os/bin
#   make -C os clean
#
# Every binary is fully static (musl), so it runs inside the initramfs
# before any shared library exists.

ROOT      ?= ..
MUSL_GCC  ?= $(ROOT)/build/sysroot/usr/bin/musl-gcc
CC        := $(MUSL_GCC)
# The processor OmniOS runs on: the x86-64 baseline, named explicitly. With
# no -march the compiler's default applies, and GCC on Ubuntu 26.04 with the
# amd64v3 packages (GitHub's ubuntu-latest) defaults to x86-64-v3 (AVX2,
# BMI2): programs that die on older processors and on QEMU's default CPU.
TARGET_CFLAGS ?= -march=x86-64 -mtune=generic
CFLAGS    := $(TARGET_CFLAGS) \
             -std=c99 -Os -Wall -Wextra -ffunction-sections -fdata-sections \
             -I lib -I gui -I kernel
LDFLAGS   := -static -Wl,--gc-sections
LDLIBS    := -lm

OUTDIR    := $(ROOT)/build/install/os/bin

BIN       := omnios-desktop ominit omnios-term omnios-files omnios-calc \
             omnios-edit omnios-sysinfo omnios-about omnios-store \
             omnios-clock omnios-snake omnios-settings omnios-taskmgr \
             omnios-calendar omnios-mines omnios-2048 omnios-tictactoe \
             omnios-update omnios-browser omx omnios-code omnios-defender \
             omnios-install

# --- object lists -----------------------------------------------------
LIB_OBJ := lib/raster.o lib/canvas.o lib/osfb.o lib/input.o lib/devinput.o
GUI_OBJ := gui/wm.o gui/protocol.o gui/client.o gui/shell.o gui/desktop.o \
           gui/catalog.o gui/theme.o gui/scenes.o gui/icons.o gui/font.o gui/settings.o gui/account.o \
           gui/updstat.o gui/netinfo.o gui/omnipkg.o
KER_OBJ := kernel/ominit.o kernel/ommount.o kernel/omdisk.o

APP_OBJ := apps/app.o

all: $(addprefix $(OUTDIR)/,$(BIN))

# --- desktop shell -----------------------------------------------------
$(OUTDIR)/omnios-desktop: gui/desktop.o gui/shell.o gui/wm.o gui/protocol.o \
		gui/catalog.o gui/theme.o gui/scenes.o gui/icons.o gui/font.o gui/settings.o gui/account.o gui/updstat.o \
		gui/netinfo.o gui/omnipkg.o lib/raster.o lib/canvas.o lib/osfb.o lib/input.o \
		lib/devinput.o lib/gfx.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

# --- PID 1 init ---------------------------------------------------------
$(OUTDIR)/ominit: $(KER_OBJ)
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# --- bundled apps --------------------------------------------------------
$(OUTDIR)/omnios-term: apps/terminal.o apps/vt.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-files: apps/files.o $(APP_OBJ) gui/client.o gui/protocol.o gui/omnipkg.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-calc: apps/calc.o $(APP_OBJ) gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-edit: apps/edit.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-sysinfo: apps/sysinfo.o $(APP_OBJ) gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-about: apps/about.o $(APP_OBJ) gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# App Store + the catalog; reads the .omni packages it downloads (omnipkg.o)
$(OUTDIR)/omnios-store: apps/store.o gui/catalog.o gui/client.o gui/protocol.o gui/omnipkg.o lib/json.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-clock: apps/clock.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-snake: apps/snake.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-settings: apps/settings.o gui/settings.o gui/account.o \
		gui/updstat.o gui/netinfo.o gui/catalog.o gui/client.o gui/protocol.o \
		gui/omnipkg.o gui/theme.o gui/scenes.o gui/icons.o gui/font.o \
		lib/raster.o lib/canvas.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# OmniOS installer: partitions and formats a disk, copies the kernel to its
# EFI System Partition and seeds the persistent data partition
$(OUTDIR)/omnios-install: apps/install.o lib/raster.o lib/canvas.o lib/osfb.o \
		lib/input.o lib/devinput.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

# OmniOS Update: no window of its own (Settings and the desktop show it)
$(OUTDIR)/omnios-update: apps/update.o gui/updstat.o gui/settings.o gui/catalog.o lib/sha256.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Browser: its own HTML engine (html.c), fonts and images
$(OUTDIR)/omnios-browser: apps/browser.o apps/html.o gui/client.o gui/protocol.o \
		gui/theme.o gui/scenes.o gui/icons.o gui/font.o lib/raster.o lib/canvas.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

# omx (installed as omni too): builds and runs OmniOS apps (.omni; OmniScript
# .oms; the older .omx)
$(OUTDIR)/omx: apps/omx.o apps/oms.o gui/client.o gui/protocol.o gui/theme.o \
		gui/scenes.o gui/icons.o gui/font.o gui/omnipkg.o lib/raster.o lib/canvas.o lib/sha256.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

# OmniOS Code: write, run and build OmniOS programs
$(OUTDIR)/omnios-code: apps/code.o gui/client.o gui/protocol.o gui/theme.o \
		gui/scenes.o gui/icons.o gui/font.o lib/raster.o lib/canvas.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

# OmniOS Defender: antivirus (signatures, quarantine, real-time protection)
$(OUTDIR)/omnios-defender: apps/defender.o gui/client.o gui/protocol.o gui/theme.o \
		gui/scenes.o gui/icons.o gui/font.o gui/omnipkg.o lib/raster.o lib/canvas.o lib/sha256.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

$(OUTDIR)/omnios-taskmgr: apps/taskmgr.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-calendar: apps/calendar.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-mines: apps/mines.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-2048: apps/game2048.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUTDIR)/omnios-tictactoe: apps/tictactoe.o gui/client.o gui/protocol.o
	@mkdir -p $(OUTDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# --- generic compile rules ----------------------------------------------
%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

# the compositor's pixel loops (glass, blur, blending) are built for speed;
# the text rasterizer, window manager and shell loop run every frame too
gui/theme.o lib/raster.o gui/font.o gui/wm.o gui/shell.o lib/canvas.o \
gui/client.o gui/protocol.o lib/input.o lib/devinput.o \
apps/oms.o apps/html.o apps/code.o apps/store.o: CFLAGS += -O2

lib/gfx.o: lib/gfx.c lib/omni.h
kernel/ominit.o: kernel/ominit.c kernel/ominit.h
kernel/ommount.o: kernel/ommount.c kernel/ominit.h
kernel/omdisk.o: kernel/omdisk.c kernel/ominit.h
gui/desktop.o: gui/shell.h
gui/shell.o: gui/shell.h gui/wm.h gui/widgets.h gui/catalog.h gui/theme.h gui/settings.h gui/account.h gui/updstat.h gui/netinfo.h gui/omnipkg.h
gui/catalog.o: gui/catalog.h
gui/theme.o: gui/theme.h gui/icons.h gui/font.h lib/omni.h
gui/font.o: gui/font.h gui/theme.h lib/omni.h vendor/stb/stb_truetype.h
gui/scenes.o: gui/theme.h lib/omni.h
gui/icons.o: gui/icons.h gui/theme.h lib/omni.h
gui/settings.o: gui/settings.h
gui/account.o: gui/account.h
gui/updstat.o: gui/updstat.h
gui/netinfo.o: gui/netinfo.h
apps/settings.o: gui/settings.h gui/account.h gui/updstat.h gui/netinfo.h gui/catalog.h gui/client.h gui/wm.h gui/theme.h gui/omnipkg.h
apps/update.o: gui/updstat.h gui/settings.h gui/catalog.h lib/sha256.h
lib/sha256.o: lib/sha256.h
gui/wm.o: gui/wm.h gui/protocol.h gui/theme.h
gui/protocol.o: gui/protocol.h
gui/client.o: gui/client.h gui/protocol.h
apps/app.o: apps/app.h gui/client.h gui/wm.h
apps/terminal.o: apps/vt.h gui/client.h gui/wm.h
apps/vt.o: apps/vt.h
apps/store.o: gui/catalog.h gui/client.h gui/wm.h gui/omnipkg.h lib/json.h
lib/json.o: lib/json.h
apps/clock.o apps/snake.o apps/taskmgr.o apps/calendar.o apps/mines.o \
apps/game2048.o apps/tictactoe.o: gui/client.h gui/wm.h
apps/files.o: apps/app.h gui/client.h gui/omnipkg.h
apps/html.o: apps/html.h gui/font.h lib/omni.h
apps/oms.o: apps/oms.h
apps/code.o: gui/client.h gui/font.h gui/theme.h gui/wm.h
apps/defender.o: gui/client.h gui/font.h gui/theme.h gui/wm.h gui/omnipkg.h lib/sha256.h
apps/omx.o: apps/oms.h gui/client.h gui/font.h gui/theme.h gui/wm.h gui/omnipkg.h lib/sha256.h vendor/stb/stb_image.h
gui/omnipkg.o: gui/omnipkg.h
apps/browser.o: apps/html.h gui/client.h gui/font.h gui/theme.h gui/wm.h vendor/stb/stb_image.h
apps/calc.o: apps/app.h gui/client.h
apps/edit.o: gui/client.h gui/wm.h
apps/sysinfo.o: apps/app.h gui/client.h
apps/about.o: apps/app.h gui/client.h
apps/install.o: lib/omni.h
lib/raster.o lib/canvas.o lib/osfb.o lib/input.o lib/devinput.o: lib/omni.h

install: all

clean:
	rm -f $(LIB_OBJ) $(GUI_OBJ) $(KER_OBJ) apps/*.o
	rm -f $(addprefix $(OUTDIR)/,$(BIN))

.PHONY: all install clean
