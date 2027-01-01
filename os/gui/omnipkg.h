/*
 * OmniOS — os/gui/omnipkg.h
 *
 * .omni: the OmniOS app format. One file is a whole app - not an ELF
 * binary, an .exe, a .dmg or an .rpm - that the kernel hands to the
 * OmniOS runner (/usr/bin/omni, binfmt_misc), so ./Paint.omni starts like
 * any program and File Manager, Start and the taskbar show it with its
 * own name and icon.
 *
 * Layout (all numbers big-endian):
 *
 *   magic    8 bytes   89 'O' 'M' 'N' 'I' 0d 0a 1a
 *   version  u32       1
 *   chunks, each: a 4-letter tag, a u32 length, then that many bytes
 *     META   the manifest, "key=value" lines: name, version, author,
 *            description, icon (a glyph), color (#rrggbb), glass (light,
 *            dark), category, permissions (files, network, system),
 *            source                                          (first, once)
 *     ICON   the app's picture: 48 x 48 pixels, R G B A bytes  (optional)
 *     CODE   the program: OmniScript bytecode ("OMS1...")        (once)
 *     SRC    source in another language (Python, Ruby, Perl, shell): the
 *            bytes are run through that language's interpreter        (once)
 *     BIN    a native program: a static ELF executable; comes instead
 *            of CODE for the App Store's native apps. omx checks the
 *            seal and runs it from /run/omni-apps/<sha256>.bin, with
 *            OMNI_APP_PATH (the .omni file) and OMNI_APP_NAME set  (once)
 *     FILE   a file the app carries: u16 name length, the name, the
 *            data; the program reads it with resource(name) or shows it
 *            with image(name)                         (any number, optional)
 *     SEAL   32 bytes: SHA-256 of every byte before this chunk   (last)
 *
 * The seal is checked before an app runs, is installed or is trusted by
 * OmniOS Defender: an app changed after it was built does not run.
 *
 * This header is the reader for the desktop (Start lists installed apps,
 * File Manager shows their icons); omx.c builds and runs them.
 */
#ifndef OMNI_OS_GUI_OMNIPKG_H
#define OMNI_OS_GUI_OMNIPKG_H

#include <stddef.h>
#include <stdint.h>

#define OMNI_PKG_MAGIC_LEN 8
extern const unsigned char omni_pkg_magic[OMNI_PKG_MAGIC_LEN];
#define OMNI_PKG_VERSION   1
#define OMNI_PKG_ICON      48           /* ICON chunk: 48 x 48 pixels       */
#define OMNI_PKG_SEAL_LEN  40           /* "SEAL" + length + SHA-256        */

/* where installed apps live: the user's Apps folder, then OmniOS's own */
#define OMNI_PKG_USER_DIR  "Apps"       /* under $HOME                      */
#define OMNI_PKG_SYS_DIR   "/usr/share/omnios/apps"

enum { OMNI_PERM_FILES = 1, OMNI_PERM_NETWORK = 2, OMNI_PERM_SYSTEM = 4 };

struct omni_pkg_info {
    char name[96], version[32], author[96], description[160];
    char icon[8], color[16], glass[16], category[32], source[128];
    char language[32];          /* "omniscript" (default), "python", ...  */
    int  perms;                 /* OMNI_PERM_*                            */
    uint32_t rgb;               /* the icon colour, 0 = none given        */
    char glyph;                 /* the icon glyph (first letter if none)  */
    uint32_t *icon_px;          /* ICON: 48 x 48 0xAARRGGBB, or NULL      */
};

/* 1 if the bytes start like an .omni app */
int  omni_pkg_is(const void *b, size_t n);

/* the n-th (0 = first) chunk with this tag in an .omni file in memory;
 * 0 with *data / *len set, or -1 */
int  omni_pkg_chunk(const unsigned char *b, size_t n, const char tag[4], int nth,
                    const unsigned char **data, uint32_t *len);

/* fill info from a manifest's "key=value" text */
void omni_pkg_manifest(const char *text, size_t n, struct omni_pkg_info *info);

/* read an app's name, icon and so on (not its seal); 0, or -1 if it is
 * not an .omni app. Free with omni_pkg_free(). */
int  omni_pkg_read_info(const char *path, struct omni_pkg_info *info);
void omni_pkg_free(struct omni_pkg_info *info);

/* "#22c55e" / "22c55e" / "0x22c55e" -> 0x22c55e (0 if not a colour) */
uint32_t omni_pkg_color(const char *s);

/* the Apps folder of the user (from $HOME): out = "/root/Apps" */
void omni_pkg_user_dir(char *out, size_t n);

#endif /* OMNI_OS_GUI_OMNIPKG_H */
