/*
 * OmniOS — os/gui/catalog.h
 *
 * The app catalog: every app OmniOS ships, and which of them are
 * installed. Shared by the desktop shell (the Start menu lists the
 * installed apps) and the App Store (which installs and removes them).
 *
 * Core apps are part of the image; the App Store also offers apps that
 * are not: those are native .omni packages downloaded from GitHub into
 * the user's Apps folder (see omni_app_store_pkg()). The installed set
 * is kept in OMNI_APPS_STATE, one app id per line; without that file the
 * preinstalled defaults apply. System apps are always installed.
 */
#ifndef OMNI_OS_GUI_CATALOG_H
#define OMNI_OS_GUI_CATALOG_H

#include <stdint.h>

#define OMNI_APPS_STATE_DIR "/var/lib/omnios"
#define OMNI_APPS_STATE     OMNI_APPS_STATE_DIR "/installed-apps"
#define OMNI_CATALOG_MAX    32

struct omni_app_info {
    const char *id;             /* stable id, stored in the state file   */
    const char *name;           /* Start menu / store label              */
    const char *path;           /* the app binary                        */
    const char *category;
    const char *summary;        /* one line for the store                */
    int         system;         /* part of OmniOS: cannot be removed     */
    int         preinstalled;   /* installed on a fresh system           */
    uint32_t    color;          /* icon colour (0xRRGGBB)                */
    char        glyph;          /* icon glyph                            */
    /* installed .omni apps (Start lists them after the catalog's) */
    const char     *arg;        /* path runs with this argument (the app) */
    const uint32_t *icon_px;    /* the app's 48 x 48 picture, or NULL    */
    /* optional store listing details (NULL/0 = sensible defaults) */
    const char *publisher;      /* maker, e.g. "OmniOS Team"             */
    const char *version;        /* release label, e.g. "2.4.0"           */
    int         rating;         /* average rating x 10 (0..50)           */
    int         ratings;        /* number of ratings                     */
};

extern const struct omni_app_info omni_catalog[];
extern const int omni_catalog_n;

/* An app the App Store downloads from GitHub as a .omni package: not part
 * of the OmniOS image, not preinstalled. The catalog keeps its listing;
 * the program lives in the user's Apps folder as <id>.omni and is run
 * through omx. Everything else is built in to /usr/bin. */
static inline int omni_app_store_pkg(const struct omni_app_info *a)
{
    return !a->system && !a->preinstalled;
}

/* index of the app with this id, or -1 */
int  omni_app_find(const char *id);

/* the catalog app a window title belongs to ("OmniOS Terminal" ->
 * Terminal, "System Information" -> System Info), or NULL */
const struct omni_app_info *omni_app_for_title(const char *title);

/* state file in use (the OMNI_APPS_STATE environment variable overrides
 * the default, for tests) */
const char *omni_apps_state_path(void);

/* installed[i] = 1 if catalog entry i is installed */
void omni_apps_load(unsigned char installed[OMNI_CATALOG_MAX]);

/* store the installed set (atomically: temp file + rename);
 * returns 0, or -1 with errno set */
int  omni_apps_save(const unsigned char installed[OMNI_CATALOG_MAX]);

#endif /* OMNI_OS_GUI_CATALOG_H */
