/*
 * OmniOS — os/gui/omnipkg.c
 *
 * Reading .omni apps (see omnipkg.h).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "omnipkg.h"

const unsigned char omni_pkg_magic[OMNI_PKG_MAGIC_LEN] = {
    0x89, 'O', 'M', 'N', 'I', '\r', '\n', 0x1a
};

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int omni_pkg_is(const void *b, size_t n)
{
    return n >= 12 && memcmp(b, omni_pkg_magic, OMNI_PKG_MAGIC_LEN) == 0;
}

int omni_pkg_chunk(const unsigned char *b, size_t n, const char tag[4], int nth,
                   const unsigned char **data, uint32_t *len)
{
    size_t off = 12;
    if (!omni_pkg_is(b, n))
        return -1;
    while (off + 8 <= n) {
        uint32_t l = get32(b + off + 4);
        if (l > n - off - 8)
            return -1;                          /* cut short           */
        if (memcmp(b + off, tag, 4) == 0 && nth-- == 0) {
            *data = b + off + 8;
            *len = l;
            return 0;
        }
        off += 8 + (size_t)l;
    }
    return -1;
}

uint32_t omni_pkg_color(const char *s)
{
    char *end;
    unsigned long v;
    if (!s)
        return 0;
    while (*s == ' ')
        s++;
    if (*s == '#')
        s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    if (!isxdigit((unsigned char)*s))
        return 0;
    v = strtoul(s, &end, 16);
    return (uint32_t)v & 0xffffff;
}

void omni_pkg_manifest(const char *text, size_t n, struct omni_pkg_info *m)
{
    char buf[4096], *line, *save = NULL;
    snprintf(buf, sizeof(buf), "%.*s", (int)(n < sizeof(buf) - 1 ? n : sizeof(buf) - 1), text);
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq++ = '\0';
#define KEY(k, f) else if (!strcmp(line, k)) snprintf(m->f, sizeof(m->f), "%s", eq)
        if (0) {}
        KEY("name", name); KEY("version", version); KEY("author", author);
        KEY("description", description); KEY("icon", icon); KEY("color", color);
        KEY("glass", glass); KEY("category", category); KEY("source", source);
        KEY("language", language);
#undef KEY
        else if (!strcmp(line, "permissions")) {
            if (strstr(eq, "files")) m->perms |= OMNI_PERM_FILES;
            if (strstr(eq, "network")) m->perms |= OMNI_PERM_NETWORK;
            if (strstr(eq, "system")) m->perms |= OMNI_PERM_SYSTEM;
        }
    }
    m->rgb = omni_pkg_color(m->color);
    m->glyph = m->icon[0] ? m->icon[0] : (m->name[0] ? m->name[0] : '?');
}

int omni_pkg_read_info(const char *path, struct omni_pkg_info *info)
{
    /* the manifest and the icon come first: the head of the file will do */
    unsigned char *b;
    const unsigned char *d;
    uint32_t len;
    ssize_t n;
    int fd;

    memset(info, 0, sizeof(*info));
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    b = malloc(65536);
    n = b ? read(fd, b, 65536) : -1;
    close(fd);
    if (n < 12 || !omni_pkg_is(b, (size_t)n) ||
        omni_pkg_chunk(b, (size_t)n, "META", 0, &d, &len) != 0) {
        free(b);
        return -1;
    }
    omni_pkg_manifest((const char *)d, len, info);
    if (!info->name[0]) {                       /* "Paint.omni" -> Paint */
        const char *base = strrchr(path, '/');
        char *dot;
        snprintf(info->name, sizeof(info->name), "%s", base ? base + 1 : path);
        if ((dot = strrchr(info->name, '.')) && dot != info->name)
            *dot = '\0';
        if (!info->icon[0])
            info->glyph = info->name[0];
    }
    if (omni_pkg_chunk(b, (size_t)n, "ICON", 0, &d, &len) == 0 &&
        len == OMNI_PKG_ICON * OMNI_PKG_ICON * 4 &&
        (info->icon_px = malloc((size_t)len)) != NULL) {
        uint32_t i;
        for (i = 0; i < len / 4; i++)
            info->icon_px[i] = (uint32_t)d[i * 4 + 3] << 24 | (uint32_t)d[i * 4] << 16 |
                               (uint32_t)d[i * 4 + 1] << 8 | d[i * 4 + 2];
    }
    free(b);
    return 0;
}

void omni_pkg_free(struct omni_pkg_info *info)
{
    free(info->icon_px);
    info->icon_px = NULL;
}

void omni_pkg_user_dir(char *out, size_t n)
{
    const char *home = getenv("HOME");
    if (!home || !*home || !strcmp(home, "/"))
        home = "/root";
    snprintf(out, n, "%s/%s", home, OMNI_PKG_USER_DIR);
}
