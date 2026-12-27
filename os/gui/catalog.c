/*
 * OmniOS — os/gui/catalog.c
 *
 * System app catalog + installed-app state (see catalog.h).
 *
 * Only the apps that are part of the OmniOS image live here. Everything
 * else (the Browser, OmniOS Code, Text Editor, Calculator, System Info,
 * Task Manager, Clock, Calendar and the games) is published as an .omni
 * package by tools/make-store.py and listed by the App Store's catalog.txt
 * fetched from GitHub.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "catalog.h"

/* The last four fields are listing details (publisher, version, rating x 10,
 * ratings); system apps are always installed and cannot be removed. */
const struct omni_app_info omni_catalog[] = {
    { "terminal", "Terminal",     "/usr/bin/omnios-term",    "System",
      "Command line with a real shell (ash).",                 1, 1, 0x334155, '>', NULL, NULL,
      "OmniOS Team", "4.2.0", 46, 214 },
    { "files",    "File Manager", "/usr/bin/omnios-files",   "System",
      "Browse the files on your system.",                      1, 1, 0xf59e0b, 'F', NULL, NULL,
      "OmniOS Team", "3.8.1", 45, 168 },
    { "settings", "Settings",     "/usr/bin/omnios-settings", "System",
      "Personalize OmniOS, manage your account and updates.",  1, 1, 0x64748b, 'G', NULL, NULL,
      "OmniOS Team", "2026.4.2", 44, 97 },
    { "defender", "OmniOS Defender", "/usr/bin/omnios-defender", "System",
      "Antivirus: scans, quarantine and real-time protection.", 1, 1, 0x1d4ed8, 'V', NULL, NULL,
      "OmniOS Security", "2026.4.2", 45, 88 },
    { "store",    "App Store",    "/usr/bin/omnios-store",   "System",
      "Get and remove apps.",                                  1, 1, 0x3b82f6, 'A', NULL, NULL,
      "OmniOS Team", "2026.4.2", 44, 183 },
    { "about",    "About OmniOS", "/usr/bin/omnios-about",   "System",
      "Version and credits.",                                  1, 1, 0x8b5cf6, 'O', NULL, NULL,
      "OmniOS Team", "2026.4.2", 40, 22 },
};
const int omni_catalog_n = (int)(sizeof(omni_catalog) / sizeof(omni_catalog[0]));

const struct omni_app_info *omni_app_for_title(const char *title)
{
    int i;
    if (!title || !title[0])
        return NULL;
    for (i = 0; i < omni_catalog_n; i++)        /* "OmniOS Terminal" */
        if (strstr(title, omni_catalog[i].name))
            return &omni_catalog[i];
    for (i = 0; i < omni_catalog_n; i++) {      /* "System Information" */
        const char *n = omni_catalog[i].name;
        size_t k = strcspn(n, " ");
        if (n[k] == ' ' && strncmp(title, n, k) == 0 &&
            (title[k] == ' ' || title[k] == '\0'))
            return &omni_catalog[i];
    }
    return NULL;
}

int omni_app_find(const char *id)
{
    int i;
    for (i = 0; i < omni_catalog_n; i++)
        if (strcmp(omni_catalog[i].id, id) == 0)
            return i;
    return -1;
}

const char *omni_apps_state_path(void)
{
    const char *p = getenv("OMNI_APPS_STATE");
    return (p && *p) ? p : OMNI_APPS_STATE;
}

void omni_apps_load(unsigned char installed[OMNI_CATALOG_MAX])
{
    char line[128];
    FILE *f;
    int i;

    for (i = 0; i < OMNI_CATALOG_MAX; i++)
        installed[i] = 0;

    f = fopen(omni_apps_state_path(), "r");
    if (!f) {                               /* fresh system: defaults */
        for (i = 0; i < omni_catalog_n; i++)
            installed[i] = (unsigned char)(omni_catalog[i].preinstalled ||
                                           omni_catalog[i].system);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s = line, *e;
        while (*s == ' ' || *s == '\t')
            s++;
        e = s + strcspn(s, " \t\r\n#");
        *e = '\0';
        if (*s && (i = omni_app_find(s)) >= 0)
            installed[i] = 1;
    }
    fclose(f);
    for (i = 0; i < omni_catalog_n; i++)
        if (omni_catalog[i].system)
            installed[i] = 1;
}

/* mkdir -p for the directory part of path */
static void make_parent_dirs(const char *path)
{
    char dir[256];
    char *p;
    snprintf(dir, sizeof(dir), "%s", path);
    p = strrchr(dir, '/');
    if (!p || p == dir)
        return;
    *p = '\0';
    for (p = dir + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(dir, 0755);
            *p = '/';
        }
    }
    mkdir(dir, 0755);
}

int omni_apps_save(const unsigned char installed[OMNI_CATALOG_MAX])
{
    const char *path = omni_apps_state_path();
    char tmp[300];
    FILE *f;
    int i, err;

    make_parent_dirs(path);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return -1;
    fprintf(f, "# OmniOS installed apps, one id per line (managed by the App Store)\n");
    for (i = 0; i < omni_catalog_n; i++)
        if (installed[i] && !omni_catalog[i].system)
            fprintf(f, "%s\n", omni_catalog[i].id);
    if (fflush(f) != 0 || ferror(f)) {
        err = errno;
        fclose(f);
        unlink(tmp);
        errno = err;
        return -1;
    }
    fclose(f);
    if (rename(tmp, path) != 0) {
        err = errno;
        unlink(tmp);
        errno = err;
        return -1;
    }
    return 0;
}
