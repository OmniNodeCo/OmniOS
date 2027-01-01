/*
 * OmniOS — os/apps/omx.c
 *
 * omni (also installed as omx): OmniOS's app runner. OmniOS programs are
 * written in OmniScript (.oms, see oms.h) and built into OmniOS apps:
 * .omni files (the format is in ../gui/omnipkg.h). One file holds the
 * whole app - its manifest (name, icon, colour, the permissions it
 * wants), its picture, the program as OmniScript bytecode, any files it
 * carries, and a SHA-256 seal over all of it. They are not ELF, .exe,
 * .dmg or .rpm files: the kernel hands them to this runner (binfmt_misc),
 * which runs them in the OmniScript virtual machine, so they work the
 * same on every OmniOS computer and can only do what the user allowed.
 *
 *   omni run FILE [ARGS]        run an app (.omni, .omx) or source (.oms)
 *   omni build SRC.oms [-o OUT] build an app (default: SRC.omni)
 *   omni pack BIN -o OUT.omni .. wrap a native ELF program as an app
 *   omni check SRC.oms          compile only, report errors
 *   omni info FILE              show the manifest and check the seal
 *   omni install FILE.omni      put the app in your Apps folder (Start)
 *   omni remove NAME            take it out again
 *   omni list                   the apps in Start
 *   omni FILE [ARGS]            the same as run (how the kernel calls it:
 *                               ominit registers .omni with binfmt_misc,
 *                               so ./Paint.omni just works)
 *
 * The older .omx executables (one manifest, the bytecode and a seal) still
 * run, and "-o NAME.omx" still builds one.
 *
 * A program's header comments are its manifest:
 *
 *   #! name: Bouncing ball
 *   #! icon: B                  a glyph, or a picture: icon: ball.png
 *   #! color: #22c55e
 *   #! description: Balls that bounce around a window
 *   #! version: 1.0
 *   #! glass: light             a glass window (light or dark)
 *   #! permissions: files, network
 *   #! include: ball.png, levels.txt     files the app carries
 *
 * Permissions: files (read and write files in your folders), network
 * (download from the internet) and system (run commands). A program has to
 * list what it needs, and you are asked once before it gets it.
 * Everything else - windows, drawing, maths, text - needs no permission.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "oms.h"
#include "../gui/client.h"
#include "../gui/omnipkg.h"
#include "../gui/font.h"
#include "../gui/theme.h"
#include "../gui/wm.h"
#include "../lib/sha256.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_TGA
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "../vendor/stb/stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static const unsigned char OMX_MAGIC[8] = { 0x89, 'O', 'M', 'X', '\r', '\n', 0x1a, '\n' };
#define OMX_VERSION 1

enum { P_FILES = OMNI_PERM_FILES, P_NETWORK = OMNI_PERM_NETWORK, P_SYSTEM = OMNI_PERM_SYSTEM };

/* the manifest of the program running (or being built) */
#define manifest omni_pkg_info
static struct manifest g_man;

/* what only building needs: the icon picture and the files to carry */
struct build_opts {
    char icon_file[PATH_MAX];
    char include[1024];
};
static struct build_opts g_build;

/* the app file, kept while it runs: its FILE chunks are resource() */
static unsigned char *g_pkg;
static size_t g_npkg;
static char g_hash[65];                 /* the program's SHA-256 (permissions) */
static int  g_granted, g_denied;        /* asked this run                      */
static char g_home[512];
static int  g_gui_console;              /* print/input go to a window          */
static struct oms_vm *g_vm;

/* ---- small helpers ----------------------------------------------------------------- */
static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    char *b = NULL;
    size_t cap = 0, len = 0, r;
    if (!f)
        return NULL;
    for (;;) {
        if (len + 65536 + 1 > cap) {
            char *nb = realloc(b, cap = cap ? cap * 2 : 131072);
            if (!nb) { free(b); fclose(f); return NULL; }
            b = nb;
        }
        r = fread(b + len, 1, cap - len - 1, f);
        if (r == 0)
            break;
        len += r;
        if (len > (size_t)64 << 20)
            break;
    }
    fclose(f);
    b[len] = '\0';
    if (n)
        *n = len;
    return b;
}

static void mkdir_p(const char *dir)
{
    char tmp[PATH_MAX], *p;
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (p = tmp + 1; *p; p++)
        if (*p == '/') { *p = '\0'; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}

static const char *perm_name(int p)
{
    return p == P_FILES ? "files" : p == P_NETWORK ? "network" : "system";
}

static const char *perm_words(int p)
{
    return p == P_FILES ? "read and change files in your folders"
         : p == P_NETWORK ? "download from the internet"
         : "run commands on this computer";
}

/* the manifest from a source's "#! key: value" lines */
static void manifest_from_source(const char *src, const char *file, struct manifest *m)
{
    const char *p = src, *base = strrchr(file, '/');
    int line;
    memset(m, 0, sizeof(*m));
    memset(&g_build, 0, sizeof(g_build));
    snprintf(m->name, sizeof(m->name), "%s", base ? base + 1 : file);
    {
        char *dot = strrchr(m->name, '.');
        if (dot && dot != m->name)
            *dot = '\0';
    }
    snprintf(m->source, sizeof(m->source), "%s", base ? base + 1 : file);
    for (line = 0; *p && line < 40; line++) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n > 2 && p[0] == '#' && p[1] == '!') {
            char key[32], val[160];
            const char *c = memchr(p, ':', n);
            if (c) {
                size_t kn = (size_t)(c - p - 2), vn = n - (size_t)(c - p) - 1;
                const char *k = p + 2, *v = c + 1;
                while (kn && isspace((unsigned char)*k)) { k++; kn--; }
                while (kn && isspace((unsigned char)k[kn - 1])) kn--;
                while (vn && isspace((unsigned char)*v)) { v++; vn--; }
                while (vn && isspace((unsigned char)v[vn - 1])) vn--;
                snprintf(key, sizeof(key), "%.*s", (int)kn, k);
                snprintf(val, sizeof(val), "%.*s", (int)vn, v);
                if (!strcasecmp(key, "name")) snprintf(m->name, sizeof(m->name), "%s", val);
                else if (!strcasecmp(key, "icon")) {
                    const char *ext = strrchr(val, '.');
                    if (ext && (!strcasecmp(ext, ".png") || !strcasecmp(ext, ".jpg") ||
                                !strcasecmp(ext, ".jpeg") || !strcasecmp(ext, ".gif") ||
                                !strcasecmp(ext, ".bmp")))
                        snprintf(g_build.icon_file, sizeof(g_build.icon_file), "%s", val);
                    else
                        snprintf(m->icon, sizeof(m->icon), "%s", val);
                }
                else if (!strcasecmp(key, "color")) snprintf(m->color, sizeof(m->color), "%s", val);
                else if (!strcasecmp(key, "version")) snprintf(m->version, sizeof(m->version), "%s", val);
                else if (!strcasecmp(key, "author")) snprintf(m->author, sizeof(m->author), "%s", val);
                else if (!strcasecmp(key, "description"))
                    snprintf(m->description, sizeof(m->description), "%s", val);
                else if (!strcasecmp(key, "category"))
                    snprintf(m->category, sizeof(m->category), "%s", val);
                else if (!strcasecmp(key, "language") || !strcasecmp(key, "lang"))
                    snprintf(m->language, sizeof(m->language), "%s", val);
                else if (!strcasecmp(key, "glass")) {
                    snprintf(m->glass, sizeof(m->glass), "%s",
                             strcasestr(val, "dark") ? "dark"
                             : (strcasestr(val, "no") || strcasestr(val, "off")) ? "" : "light");
                }
                else if (!strcasecmp(key, "include"))
                    snprintf(g_build.include, sizeof(g_build.include), "%s", val);
                else if (!strcasecmp(key, "permissions")) {
                    if (strcasestr(val, "file")) m->perms |= P_FILES;
                    if (strcasestr(val, "net")) m->perms |= P_NETWORK;
                    if (strcasestr(val, "system")) m->perms |= P_SYSTEM;
                }
            }
        }
        p = e ? e + 1 : p + n;
    }
    m->rgb = omni_pkg_color(m->color);
    m->glyph = m->icon[0] ? m->icon[0] : (m->name[0] ? m->name[0] : '?');
}

static void manifest_text(const struct manifest *m, char *out, size_t n)
{
    char perms[64] = "";
    int k;
    for (k = 1; k <= P_SYSTEM; k <<= 1)
        if (m->perms & k)
            snprintf(perms + strlen(perms), sizeof(perms) - strlen(perms), "%s%s",
                     perms[0] ? "," : "", perm_name(k));
    {
        const char *lang = m->language[0] ? m->language : "omniscript";
        snprintf(out, n, "name=%s\nicon=%s\ncolor=%s\nversion=%s\nauthor=%s\npermissions=%s\n"
                 "source=%s\ndescription=%s\nglass=%s\ncategory=%s\nlanguage=%s\n",
                 m->name, m->icon, m->color, m->version, m->author, perms, m->source,
                 m->description, m->glass, m->category, lang);
    }
}

static void manifest_parse(const char *t, size_t n, struct manifest *m)
{
    memset(m, 0, sizeof(*m));
    omni_pkg_manifest(t, n, m);
}

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
}

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* an .omx file in memory: checks magic, sizes and the seal */
static int omx_parse(const unsigned char *b, size_t n, struct manifest *m,
                     const unsigned char **code, size_t *ncode, char *why, size_t wn)
{
    uint32_t mlen, clen;
    struct sha256 s;
    unsigned char digest[32];
    if (n < 8 + 4 + 4 + 4 + 32 || memcmp(b, OMX_MAGIC, 8) != 0) {
        snprintf(why, wn, "this isn't an OmniOS executable");
        return -1;
    }
    if (get32(b + 8) != OMX_VERSION) {
        snprintf(why, wn, "it was made for a newer OmniOS (format %u)", get32(b + 8));
        return -1;
    }
    mlen = get32(b + 12);
    if (mlen > n - 52) {
        snprintf(why, wn, "it is damaged (cut short)");
        return -1;
    }
    clen = get32(b + 16 + mlen);
    if ((size_t)clen != n - 20 - mlen - 32) {
        snprintf(why, wn, "it is damaged (sizes don't match)");
        return -1;
    }
    sha_init(&s);
    sha_update(&s, b, n - 32);
    sha_final_bin(&s, digest);
    if (memcmp(digest, b + n - 32, 32) != 0) {
        snprintf(why, wn, "it was changed or damaged after it was built (its seal doesn't match)");
        return -1;
    }
    manifest_parse((const char *)b + 16, mlen, m);
    *code = b + 20 + mlen;
    *ncode = clen;
    return 0;
}

/* an .omni app in memory: checks magic, the chunks and the seal */
static int omni_parse(const unsigned char *b, size_t n, struct manifest *m,
                      const unsigned char **code, size_t *ncode,
                      const unsigned char **bin, size_t *nbin,
                      const unsigned char **src, size_t *nsrc,
                      char *why, size_t wn)
{
    const unsigned char *d;
    uint32_t len;
    struct sha256 s;
    unsigned char digest[32];
    size_t off = 12;

    if (n < 12 + OMNI_PKG_SEAL_LEN || !omni_pkg_is(b, n)) {
        snprintf(why, wn, "this isn't an OmniOS app");
        return -1;
    }
    if (get32(b + 8) != OMNI_PKG_VERSION) {
        snprintf(why, wn, "it was made for a newer OmniOS (format %u)", get32(b + 8));
        return -1;
    }
    while (off + 8 <= n) {                          /* the chunks fit exactly */
        uint32_t l = get32(b + off + 4);
        if (l > n - off - 8)
            break;
        off += 8 + (size_t)l;
    }
    if (off != n || memcmp(b + n - OMNI_PKG_SEAL_LEN, "SEAL", 4) != 0 ||
        get32(b + n - OMNI_PKG_SEAL_LEN + 4) != 32) {
        snprintf(why, wn, "it is damaged (cut short, or no seal)");
        return -1;
    }
    sha_init(&s);
    sha_update(&s, b, n - OMNI_PKG_SEAL_LEN);
    sha_final_bin(&s, digest);
    if (memcmp(digest, b + n - 32, 32) != 0) {
        snprintf(why, wn, "it was changed or damaged after it was built (its seal doesn't match)");
        return -1;
    }
    if (omni_pkg_chunk(b, n, "META", 0, &d, &len) != 0) {
        snprintf(why, wn, "it has no manifest");
        return -1;
    }
    memset(m, 0, sizeof(*m));
    omni_pkg_manifest((const char *)d, len, m);
    *code = NULL;
    *ncode = 0;
    if (bin)
        *bin = NULL;
    if (nbin)
        *nbin = 0;
    if (src)
        *src = NULL;
    if (nsrc)
        *nsrc = 0;
    if (omni_pkg_chunk(b, n, "CODE", 0, &d, &len) == 0) {
        *code = d;
        *ncode = len;
        return 0;
    }
    if (bin && omni_pkg_chunk(b, n, "BIN", 0, &d, &len) == 0) {
        *bin = d;
        *nbin = len;
        return 0;
    }
    if (src && omni_pkg_chunk(b, n, "SRC", 0, &d, &len) == 0) {
        *src = d;
        *nsrc = len;
        return 0;
    }
    snprintf(why, wn, "it has no program in it");
    return -1;
}

/* a file the running app carries (a FILE chunk): its bytes, or NULL */
static const unsigned char *pkg_file(const char *name, uint32_t *len)
{
    const unsigned char *d;
    uint32_t l;
    int k;
    if (!g_pkg || !name)
        return NULL;
    for (k = 0; omni_pkg_chunk(g_pkg, g_npkg, "FILE", k, &d, &l) == 0; k++) {
        uint32_t nl;
        if (l < 2)
            continue;
        nl = (uint32_t)d[0] << 8 | d[1];
        if (nl + 2 <= l && strlen(name) == nl && memcmp(d + 2, name, nl) == 0) {
            *len = l - 2 - nl;
            return d + 2 + nl;
        }
    }
    return NULL;
}

/* the 48 x 48 picture of the running app (ICON), or NULL */
static uint32_t g_icon_px[OMNI_PKG_ICON * OMNI_PKG_ICON];
static int g_has_icon;

static void pkg_icon_load(void)
{
    const unsigned char *d;
    uint32_t len, i;
    g_has_icon = 0;
    if (!g_pkg || omni_pkg_chunk(g_pkg, g_npkg, "ICON", 0, &d, &len) != 0 ||
        len != OMNI_PKG_ICON * OMNI_PKG_ICON * 4)
        return;
    for (i = 0; i < len / 4; i++)
        g_icon_px[i] = (uint32_t)d[i * 4 + 3] << 24 | (uint32_t)d[i * 4] << 16 |
                       (uint32_t)d[i * 4 + 1] << 8 | d[i * 4 + 2];
    g_has_icon = 1;
}

/* a window of the running program shows its icon (title bar, taskbar) */
static void win_icon(struct omni_client_conn *c)
{
    if (g_has_icon)
        omni_client_wicon(c, g_icon_px);
    else if (g_man.glyph)
        omni_client_appicon(c, g_man.rgb, g_man.glyph);
}

/* ---- the console window (programs started from the desktop) ----------------------- */
#define CON_W     720
#define CON_H     440
#define CON_LINES 400

static struct {
    struct omni_client_conn c;
    int open, failed;
    char *line[CON_LINES];
    int nline;
    char partial[1024];
    char input[512];
    int reading;
    uint32_t *px;
    struct raster r;
} g_con;

static void con_draw(void)
{
    int rows = (CON_H - 20) / 18, first, i, y;
    if (!g_con.open)
        return;
    raster_fill(&g_con.r, 0, 0, CON_W, CON_H, 0xd80c0f14);     /* dark glass */
    first = g_con.nline + 1 > rows ? g_con.nline + 1 - rows : 0;
    for (i = first, y = 10; i <= g_con.nline; i++, y += 18) {
        char tmp[1600];
        const char *s;
        if (i < g_con.nline) {
            s = g_con.line[i % CON_LINES] ? g_con.line[i % CON_LINES] : "";
        } else {
            snprintf(tmp, sizeof(tmp), "%s%s%s", g_con.partial, g_con.reading ? g_con.input : "",
                     g_con.reading ? "_" : "");
            s = tmp;
        }
        {
            const char *p = s;
            int x = 12;
            while (*p && x < CON_W - 8) {
                uint32_t cp = omni_utf8_next(&p);
                const unsigned char *g = omni_glyph8(cp < 128 ? cp : '?');
                int gx, gy;
                for (gy = 0; gy < 16; gy++)
                    for (gx = 0; gx < 8; gx++)
                        if ((g[gy / 2] >> gx) & 1)
                            raster_px(&g_con.r, x + gx, y + gy, 0xffd7dde5);
                x += 8;
            }
        }
    }
    omni_client_blita(&g_con.c, 0, 0, CON_W, CON_H, g_con.px, CON_W);
}

static int con_open(void)
{
    char title[128];
    if (g_con.open)
        return 1;
    if (g_con.failed)
        return 0;
    snprintf(title, sizeof(title), "%s - Console", g_man.name[0] ? g_man.name : "Program");
    g_con.px = malloc((size_t)CON_W * CON_H * 4);
    if (!g_con.px || omni_client_open(&g_con.c, title) < 0 ||
        omni_client_window(&g_con.c, title, CON_W, CON_H + OMNI_WM_TITLE_H) < 0) {
        g_con.failed = 1;
        return 0;
    }
    raster_init(&g_con.r, g_con.px, CON_W, CON_H, CON_W);
    omni_client_glass(&g_con.c, OMNI_GLASS_DARK);
    win_icon(&g_con.c);
    g_con.open = 1;
    return 1;
}

static void con_line(const char *s, size_t n)
{
    char *l = malloc(n + 1);
    if (!l)
        return;
    memcpy(l, s, n);
    l[n] = '\0';
    free(g_con.line[g_con.nline % CON_LINES]);
    g_con.line[g_con.nline % CON_LINES] = l;
    g_con.nline++;
}

static void con_write(void *ctx, const char *s, size_t n)
{
    size_t i, start = 0;
    (void)ctx;
    if (!g_gui_console || !con_open()) {
        fwrite(s, 1, n, stdout);
        fflush(stdout);
        return;
    }
    for (i = 0; i < n; i++)
        if (s[i] == '\n') {
            char tmp[2048];
            snprintf(tmp, sizeof(tmp), "%s%.*s", g_con.partial, (int)(i - start), s + start);
            con_line(tmp, strlen(tmp));
            g_con.partial[0] = '\0';
            start = i + 1;
        }
    if (start < n) {
        size_t l = strlen(g_con.partial);
        snprintf(g_con.partial + l, sizeof(g_con.partial) - l, "%.*s", (int)(n - start), s + start);
    }
    con_draw();
}

static void con_err(void *ctx, const char *s, size_t n)
{
    if (!g_gui_console) {
        (void)ctx;
        fwrite(s, 1, n, stderr);
        return;
    }
    con_write(ctx, s, n);
}

/* wait for the console's window to be closed (or Esc) */
static void con_wait_close(void)
{
    if (!g_con.open)
        return;
    con_write(NULL, "\n[The program has finished. Close this window when you are done.]\n", 69);
    for (;;) {
        struct omni_client_event e;
        struct pollfd pf = { g_con.c.fd, POLLIN, 0 };
        int r;
        if (poll(&pf, 1, -1) < 0 && errno != EINTR)
            break;
        while ((r = omni_client_poll(&g_con.c, &e)) > 0)
            if (e.type == 3 || (e.type == 1 && e.pressed && e.key == 1))
                return;
        if (r < 0)
            return;
    }
}

static char *con_read(void *ctx, const char *prompt)
{
    (void)ctx;
    if (!g_gui_console || !con_open()) {
        char buf[4096];
        fputs(prompt, stdout);
        fflush(stdout);
        if (!fgets(buf, sizeof(buf), stdin))
            return NULL;
        buf[strcspn(buf, "\r\n")] = '\0';
        return strdup(buf);
    }
    con_write(NULL, prompt, strlen(prompt));
    g_con.input[0] = '\0';
    g_con.reading = 1;
    con_draw();
    for (;;) {
        struct omni_client_event e;
        struct pollfd pf = { g_con.c.fd, POLLIN, 0 };
        int r;
        if (poll(&pf, 1, -1) < 0 && errno != EINTR)
            return NULL;
        while ((r = omni_client_poll(&g_con.c, &e)) > 0) {
            size_t l = strlen(g_con.input);
            if (e.type == 3) {
                g_con.reading = 0;
                g_con.open = 0;
                return NULL;
            }
            if (e.type != 1 || !e.pressed)
                continue;
            if (e.key == 28) {                         /* Enter */
                char *line = strdup(g_con.input);
                g_con.reading = 0;
                con_write(NULL, g_con.input, strlen(g_con.input));
                con_write(NULL, "\n", 1);
                return line;
            }
            if (e.key == 14) {                         /* Backspace */
                if (l > 0)
                    g_con.input[l - 1] = '\0';
            } else if ((unsigned char)e.text >= 32 && l + 1 < sizeof(g_con.input)) {
                g_con.input[l] = e.text;
                g_con.input[l + 1] = '\0';
            }
            con_draw();
        }
        if (r < 0)
            return NULL;
    }
}

/* ---- permissions ---------------------------------------------------------------------- */
static void perm_store_path(char *out, size_t n)
{
    snprintf(out, n, "%s/.omnios/permissions", g_home);
}

/* stored answer for (program, permission): 1 allow, 0 deny, -1 not asked */
static int perm_stored(int p)
{
    char path[600], line[256];
    FILE *f;
    int ans = -1;
    perm_store_path(path, sizeof(path));
    if (!(f = fopen(path, "r")))
        return -1;
    while (fgets(line, sizeof(line), f)) {
        char h[80], name[24], a[16];
        if (sscanf(line, "%79s %23s %15s", h, name, a) == 3 && !strcmp(h, g_hash) &&
            !strcmp(name, perm_name(p)))
            ans = !strcmp(a, "allow");
    }
    fclose(f);
    return ans;
}

static void perm_save(int p, int allow)
{
    char path[600], dir[560];
    FILE *f;
    snprintf(dir, sizeof(dir), "%s/.omnios", g_home);
    mkdir_p(dir);
    perm_store_path(path, sizeof(path));
    if ((f = fopen(path, "a")) != NULL) {
        fprintf(f, "%s %s %s %s\n", g_hash, perm_name(p), allow ? "allow" : "deny", g_man.name);
        fclose(f);
    }
}

/* a small window: "<name> wants to ..." [Don't allow] [Allow] */
static int ask_window(int p)
{
    struct omni_client_conn c;
    char title[160], line[200];
    int W = 460, H = 190, answer = 0;
    memset(&c, 0, sizeof(c));
    if (omni_client_open(&c, "Permission") < 0)
        return -1;
    snprintf(title, sizeof(title), "Allow %s?", g_man.name);
    if (omni_client_window(&c, title, W, H + OMNI_WM_TITLE_H) < 0) {
        omni_client_close(&c);
        return -1;
    }
    omni_client_clear(&c, 0xffffff);
    omni_client_icon(&c, 24, 24, 48, 0x2563eb, 'V');
    snprintf(line, sizeof(line), "%s wants to %s.", g_man.name, perm_words(p));
    omni_client_ftext(&c, 90, 24, W - 110, 0, 16, 1, 0x1f2328, "Allow this program?");
    omni_client_ftext(&c, 90, 52, W - 110, 0, 13, 0, 0x1f2328, line);
    omni_client_ftext(&c, 90, 74, W - 110, 0, 13, 0, 0x5f6b7a,
                      "OmniOS remembers your answer for this program.");
    omni_client_rfill(&c, W - 250, H - 54, 110, 34, 6, 0xd0d5dc);
    omni_client_rfill(&c, W - 249, H - 53, 108, 32, 5, 0xf6f7f9);
    omni_client_ftext(&c, W - 250, H - 46, 110, 1, 14, 0, 0x1f2328, "Don't allow");
    omni_client_rfill(&c, W - 130, H - 54, 110, 34, 6, 0x2563eb);
    omni_client_ftext(&c, W - 130, H - 46, 110, 1, 14, 1, 0xffffff, "Allow");
    for (;;) {
        struct omni_client_event e;
        struct pollfd pf = { c.fd, POLLIN, 0 };
        int r;
        if (poll(&pf, 1, -1) < 0 && errno != EINTR)
            break;
        while ((r = omni_client_poll(&c, &e)) > 0) {
            if (e.type == 3) { omni_client_close(&c); return 0; }
            if (e.type == 2 && e.pressed && e.y >= H - 54 && e.y < H - 20) {
                if (e.x >= W - 130 && e.x < W - 20) answer = 1;
                else if (e.x >= W - 250 && e.x < W - 140) answer = 0;
                else continue;
                omni_client_close(&c);
                return answer;
            }
            if (e.type == 1 && e.pressed && e.key == 1) { omni_client_close(&c); return 0; }
        }
        if (r < 0)
            break;
    }
    omni_client_close(&c);
    return 0;
}

/* may the program use p? asks once (window from the desktop, else here) */
static int allowed(struct oms_vm *vm, int p)
{
    int ans;
    if (g_granted & p)
        return 1;
    if (g_denied & p)
        return oms_error(vm, "you didn't allow this program to %s", perm_words(p)) == 0;
    if (!(g_man.perms & p)) {
        oms_error(vm, "this program didn't ask to %s (add '#! permissions: %s' at the top)",
                  perm_words(p), perm_name(p));
        return 0;
    }
    if (getenv("OMX_ALLOW") && strstr(getenv("OMX_ALLOW"), perm_name(p)))
        ans = 1;                                       /* tests, the IDE's own runs */
    else if ((ans = perm_stored(p)) < 0) {
        if (getenv("OMNI_DESKTOP") || !isatty(0))
            ans = ask_window(p);
        if (ans < 0) {                                 /* no desktop: ask here */
            char buf[16];
            fprintf(stderr, "%s wants to %s. Allow? [y/N] ", g_man.name, perm_words(p));
            ans = fgets(buf, sizeof(buf), stdin) && (buf[0] == 'y' || buf[0] == 'Y');
        }
        perm_save(p, ans);
    }
    if (ans)
        g_granted |= p;
    else {
        g_denied |= p;
        oms_error(vm, "you didn't allow this program to %s", perm_words(p));
    }
    return ans;
}

/* files: only in the user's folders, /tmp and removable drives */
static int path_ok(struct oms_vm *vm, const char *in, char *out, size_t n)
{
    char abs[PATH_MAX], dir[PATH_MAX], real[PATH_MAX], *slash;
    const char *roots[] = { g_home, "/tmp", "/media", "/mnt", NULL };
    int i;
    if (in[0] == '~' && (in[1] == '/' || !in[1]))
        snprintf(abs, sizeof(abs), "%s%s", g_home, in + 1);
    else if (in[0] == '/')
        snprintf(abs, sizeof(abs), "%s", in);
    else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd)))
            snprintf(cwd, sizeof(cwd), "%s", g_home);
        snprintf(abs, sizeof(abs), "%s/%s", cwd, in);
    }
    /* resolve the folder (it exists), keep the last part */
    snprintf(dir, sizeof(dir), "%s", abs);
    slash = strrchr(dir, '/');
    if (realpath(abs, real) == NULL) {
        if (!slash)
            return oms_error(vm, "bad path '%s'", in) == 0;
        *slash = '\0';
        if (realpath(dir[0] ? dir : "/", real) == NULL)
            return oms_error(vm, "the folder of '%s' doesn't exist", in) == 0;
        snprintf(real + strlen(real), sizeof(real) - strlen(real), "/%s", slash + 1);
    }
    for (i = 0; roots[i]; i++) {
        size_t l = strlen(roots[i]);
        if (l && strncmp(real, roots[i], l) == 0 && (real[l] == '/' || real[l] == '\0')) {
            snprintf(out, n, "%s", real);
            return 1;
        }
    }
    return oms_error(vm, "programs may only use files in your folders, /tmp and drives, "
                     "not '%s'", real) == 0;
}

static int file_arg(struct oms_vm *vm, int argc, oms_value *a, int i, char *out, size_t n)
{
    const char *s;
    if (i >= argc || !(s = oms_str_of(a[i], NULL)))
        return oms_error(vm, "expected a file name") == 0;
    if (!allowed(vm, P_FILES))
        return 0;
    return path_ok(vm, s, out, n);
}

/* ---- files, network, system ---------------------------------------------------------- */
static int n_read(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    char path[PATH_MAX];
    size_t n;
    char *b;
    if (!file_arg(vm, argc, a, 0, path, sizeof(path))) return -1;
    b = slurp(path, &n);
    *ret = b ? oms_str(vm, b, n) : oms_nil();
    free(b);
    return 0;
}

static int write_common(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret, const char *mode)
{
    char path[PATH_MAX], *t;
    FILE *f;
    int ok;
    if (argc != 2) return oms_error(vm, "use %s(file, text)", mode[0] == 'a' ? "append" : "write");
    if (!file_arg(vm, argc, a, 0, path, sizeof(path))) return -1;
    t = oms_to_text(a[1]);
    f = fopen(path, mode);
    ok = f && fputs(t, f) >= 0;
    if (f && fclose(f) != 0) ok = 0;
    free(t);
    *ret = oms_bool(ok);
    return 0;
}

static int n_write(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret) { return write_common(vm, argc, a, ret, "w"); }
static int n_append(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret) { return write_common(vm, argc, a, ret, "a"); }

static int n_exists(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    char path[PATH_MAX];
    if (!file_arg(vm, argc, a, 0, path, sizeof(path))) return -1;
    *ret = oms_bool(access(path, F_OK) == 0);
    return 0;
}

static int n_listdir(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    char path[PATH_MAX];
    DIR *d;
    struct dirent *de;
    oms_value l;
    if (!file_arg(vm, argc, a, 0, path, sizeof(path))) return -1;
    if (!(d = opendir(path))) { *ret = oms_nil(); return 0; }
    l = oms_list_new(vm);
    while ((de = readdir(d)) != NULL)
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
            oms_list_push(vm, l, oms_cstr(vm, de->d_name));
    closedir(d);
    *ret = l;
    return 0;
}

static int n_mkdir(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    char path[PATH_MAX];
    if (!file_arg(vm, argc, a, 0, path, sizeof(path))) return -1;
    *ret = oms_bool(mkdir(path, 0755) == 0 || errno == EEXIST);
    return 0;
}

static int n_remove(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    char path[PATH_MAX];
    if (!file_arg(vm, argc, a, 0, path, sizeof(path))) return -1;
    *ret = oms_bool(remove(path) == 0);
    return 0;
}

/* run argv, return its output (at most 16 MB) */
static char *capture(char *const argv[], size_t *n, int *status)
{
    int pfd[2];
    pid_t pid;
    char *b = NULL;
    size_t cap = 0, len = 0;
    ssize_t r;
    if (pipe(pfd) < 0)
        return NULL;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        dup2(pfd[1], 1);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
        close(pfd[0]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    for (;;) {
        if (len + 65536 + 1 > cap) {
            char *nb = realloc(b, cap = cap ? cap * 2 : 65536 * 2);
            if (!nb) break;
            b = nb;
        }
        r = read(pfd[0], b + len, cap - len - 1);
        if (r <= 0)
            break;
        len += (size_t)r;
        if (len > (size_t)16 << 20)
            break;
    }
    close(pfd[0]);
    waitpid(pid, status, 0);
    if (b)
        b[len] = '\0';
    *n = len;
    return b;
}

static int n_fetch(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    const char *url = argc > 0 ? oms_str_of(a[0], NULL) : NULL;
    const char *w = getenv("OMNI_WGET");
    char *argv[12], *b;
    size_t n = 0;
    int st = 0, k = 0;
    if (!url) return oms_error(vm, "use fetch(url)");
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))
        return oms_error(vm, "only http:// and https:// addresses");
    if (!allowed(vm, P_NETWORK)) return -1;
    if (!w || !*w)
        w = access("/bin/busybox", X_OK) == 0 ? "/bin/busybox" : "wget";
    argv[k++] = (char *)w;
    if (strstr(w, "busybox"))
        argv[k++] = "wget";
    argv[k++] = "-q";
    argv[k++] = "-T";
    argv[k++] = "25";
    argv[k++] = "-O";
    argv[k++] = "-";
    argv[k++] = (char *)url;
    argv[k] = NULL;
    b = capture(argv, &n, &st);
    *ret = (b && WIFEXITED(st) && WEXITSTATUS(st) == 0) ? oms_str(vm, b, n) : oms_nil();
    free(b);
    return 0;
}

static int n_run(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    const char *cmd = argc > 0 ? oms_str_of(a[0], NULL) : NULL;
    char *argv[4], *b;
    size_t n = 0;
    int st = 0;
    if (!cmd) return oms_error(vm, "use run(command)");
    if (!allowed(vm, P_SYSTEM)) return -1;
    argv[0] = "/bin/sh";
    argv[1] = "-c";
    argv[2] = (char *)cmd;
    argv[3] = NULL;
    b = capture(argv, &n, &st);
    *ret = b ? oms_str(vm, b, n) : oms_nil();
    free(b);
    return 0;
}

/* ---- windows and drawing --------------------------------------------------------------- */
static struct {
    struct omni_client_conn c;
    int open, closed, told, dirty, w, h;    /* told: the close was delivered */
    int glass;                              /* OMNI_GLASS_* (the manifest)   */
    uint32_t *px;
    struct raster r;
} g_win;

/* a glass window's background: what clear() with no colour gives */
#define GLASS_LIGHT_BG 0xc4fbfcfeu          /* 0xAARRGGBB                    */
#define GLASS_DARK_BG  0xb4101318u

/* show the window: its pixels with their alpha if it is glass */
static void win_show(void)
{
    if (g_win.glass)
        omni_client_blita(&g_win.c, 0, 0, g_win.w, g_win.h, g_win.px, g_win.w);
    else
        omni_client_blit(&g_win.c, 0, 0, g_win.w, g_win.h, g_win.px, g_win.w);
}

struct img_cache { char path[PATH_MAX]; int w, h; uint32_t *px; };
static struct img_cache g_img[16];
static int g_nimg;

static int num_arg(struct oms_vm *vm, int argc, oms_value *a, int i, double *out, double dflt)
{
    if (i >= argc) {
        if (isnan(dflt))
            return oms_error(vm, "missing value %d", i + 1);
        *out = dflt;
        return 0;
    }
    if (a[i].t != OMS_NUM)
        return oms_error(vm, "value %d must be a number", i + 1);
    *out = a[i].u.n;
    return 0;
}

static int need_win(struct oms_vm *vm)
{
    if (!g_win.open)
        return oms_error(vm, "open a window first: window(\"title\", width, height)");
    return 0;
}

static int n_window(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    const char *title = argc > 0 ? oms_str_of(a[0], NULL) : NULL;
    double w, h;
    if (!title) return oms_error(vm, "use window(\"title\", width, height)");
    if (num_arg(vm, argc, a, 1, &w, 480) || num_arg(vm, argc, a, 2, &h, 360)) return -1;
    if (w < 80) w = 80;
    if (h < 60) h = 60;
    if (w > 1600) w = 1600;
    if (h > 1000) h = 1000;
    if (g_win.open) {                                   /* again: a new title */
        omni_client_title(&g_win.c, title);
        *ret = oms_bool(1);
        return 0;
    }
    if (omni_client_open(&g_win.c, title) < 0)
        return oms_error(vm, "there is no desktop to open a window on");
    if (omni_client_window(&g_win.c, title, (int)w, (int)h + OMNI_WM_TITLE_H) < 0)
        return oms_error(vm, "the desktop didn't open the window");
    omni_client_want_pointer(&g_win.c);
    g_win.glass = !g_man.glass[0] ? OMNI_GLASS_OFF
                : !strcmp(g_man.glass, "dark") ? OMNI_GLASS_DARK : OMNI_GLASS_LIGHT;
    if (g_win.glass) {
        omni_client_glass(&g_win.c, g_win.glass);
        th_alpha = 1;                       /* drawing goes over the glass  */
    }
    win_icon(&g_win.c);
    g_win.w = (int)w;
    g_win.h = (int)h;
    g_win.px = malloc((size_t)g_win.w * (size_t)g_win.h * 4);
    if (!g_win.px) return oms_error(vm, "out of memory");
    raster_init(&g_win.r, g_win.px, g_win.w, g_win.h, g_win.w);
    raster_fill(&g_win.r, 0, 0, g_win.w, g_win.h,
                g_win.glass == OMNI_GLASS_DARK ? GLASS_DARK_BG
                : g_win.glass ? GLASS_LIGHT_BG : 0xffffffff);
    g_win.open = 1;
    g_win.dirty = 1;
    *ret = oms_bool(1);
    return 0;
}

/* colours: 0xRRGGBB, or rgb(r, g, b, alpha) for a see-through one (the
 * top byte is 255 - alpha, so plain colours are opaque) */
static uint32_t col(double c) { return (uint32_t)(long long)c & 0xffffff; }
static unsigned col_a(double c) { return 255 - (((uint32_t)(long long)c >> 24) & 255); }
static uint32_t col_argb(double c) { return (uint32_t)col_a(c) << 24 | col(c); }

/* clear(), clear(color) or clear(color, x, y, w, h): set the pixels
 * (see-through colours too: in a glass window that brings the glass
 * back); no colour or nil = the window's own (GLASS in a glass window) */
static int n_clear(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double c, x, y, w, h;
    uint32_t v = g_win.glass == OMNI_GLASS_DARK ? GLASS_DARK_BG
               : g_win.glass ? GLASS_LIGHT_BG : 0xffffffff;
    if (need_win(vm)) return -1;
    if (argc > 0 && a[0].t != OMS_NIL) {
        if (num_arg(vm, argc, a, 0, &c, 0xffffff)) return -1;
        v = col_argb(c);
    }
    if (num_arg(vm, argc, a, 1, &x, 0) || num_arg(vm, argc, a, 2, &y, 0) ||
        num_arg(vm, argc, a, 3, &w, g_win.w) || num_arg(vm, argc, a, 4, &h, g_win.h))
        return -1;
    raster_fill(&g_win.r, (int)x, (int)y, (int)w, (int)h, v);
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_rect(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double x, y, w, h, c;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &x, NAN) || num_arg(vm, argc, a, 1, &y, NAN) ||
        num_arg(vm, argc, a, 2, &w, NAN) || num_arg(vm, argc, a, 3, &h, NAN) ||
        num_arg(vm, argc, a, 4, &c, 0)) return -1;
    if (col_a(c) == 255)
        raster_fill(&g_win.r, (int)x, (int)y, (int)w, (int)h, 0xff000000u | col(c));
    else                                        /* see-through: on top */
        th_fill_a(&g_win.r, (int)x, (int)y, (int)w, (int)h, col(c), col_a(c));
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_box(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double x, y, w, h, c;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &x, NAN) || num_arg(vm, argc, a, 1, &y, NAN) ||
        num_arg(vm, argc, a, 2, &w, NAN) || num_arg(vm, argc, a, 3, &h, NAN) ||
        num_arg(vm, argc, a, 4, &c, 0)) return -1;
    if (w > 0 && h > 0) {
        th_fill_a(&g_win.r, (int)x, (int)y, (int)w, 1, col(c), col_a(c));
        if (h > 1)
            th_fill_a(&g_win.r, (int)x, (int)y + (int)h - 1, (int)w, 1, col(c), col_a(c));
        if (h > 2) {
            th_fill_a(&g_win.r, (int)x, (int)y + 1, 1, (int)h - 2, col(c), col_a(c));
            if (w > 1)
                th_fill_a(&g_win.r, (int)x + (int)w - 1, (int)y + 1, 1, (int)h - 2, col(c),
                          col_a(c));
        }
    }
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_rrect(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double x, y, w, h, r, c;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &x, NAN) || num_arg(vm, argc, a, 1, &y, NAN) ||
        num_arg(vm, argc, a, 2, &w, NAN) || num_arg(vm, argc, a, 3, &h, NAN) ||
        num_arg(vm, argc, a, 4, &r, 8) || num_arg(vm, argc, a, 5, &c, 0)) return -1;
    if (w > 0 && h > 0) {
        if (r > w / 2) r = w / 2;
        if (r > h / 2) r = h / 2;
        th_round_rect(&g_win.r, (int)x, (int)y, (int)w, (int)h, r < 0 ? 0 : (int)r, col(c),
                      col_a(c));
    }
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_circle(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double cx, cy, r, c;
    int x, y;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &cx, NAN) || num_arg(vm, argc, a, 1, &cy, NAN) ||
        num_arg(vm, argc, a, 2, &r, NAN) || num_arg(vm, argc, a, 3, &c, 0)) return -1;
    if (r > 2000) r = 2000;
    for (y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
        for (x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
            double dx = x + 0.5 - cx, dy = y + 0.5 - cy, d = sqrt(dx * dx + dy * dy);
            double cov = r + 0.5 - d;
            if (cov > 0)
                th_px(&g_win.r, x, y, col(c), cov >= 1 ? col_a(c) : (unsigned)(cov * col_a(c)));
        }
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_line(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double x0, y0, x1, y1, c, wd;
    int x, y, xa, xb, ya, yb;
    double dx, dy, l2;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &x0, NAN) || num_arg(vm, argc, a, 1, &y0, NAN) ||
        num_arg(vm, argc, a, 2, &x1, NAN) || num_arg(vm, argc, a, 3, &y1, NAN) ||
        num_arg(vm, argc, a, 4, &c, 0) || num_arg(vm, argc, a, 5, &wd, 1.5)) return -1;
    if (wd < 0.5) wd = 0.5;
    if (wd > 100) wd = 100;
    xa = (int)(fmin(x0, x1) - wd - 1); xb = (int)(fmax(x0, x1) + wd + 1);
    ya = (int)(fmin(y0, y1) - wd - 1); yb = (int)(fmax(y0, y1) + wd + 1);
    if (xa < 0) xa = 0;
    if (ya < 0) ya = 0;
    if (xb > g_win.w) xb = g_win.w;
    if (yb > g_win.h) yb = g_win.h;
    dx = x1 - x0; dy = y1 - y0; l2 = dx * dx + dy * dy;
    for (y = ya; y < yb; y++)
        for (x = xa; x < xb; x++) {
            double px = x + 0.5 - x0, py = y + 0.5 - y0, t = l2 > 0 ? (px * dx + py * dy) / l2 : 0;
            double ex, ey, cov;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            ex = px - t * dx; ey = py - t * dy;
            cov = wd / 2 + 0.5 - sqrt(ex * ex + ey * ey);
            if (cov > 0)
                th_px(&g_win.r, x, y, col(c), cov >= 1 ? col_a(c) : (unsigned)(cov * col_a(c)));
        }
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_text(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double x, y, c, size, bold;
    char *t;
    int w;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &x, NAN) || num_arg(vm, argc, a, 1, &y, NAN)) return -1;
    if (argc < 3) return oms_error(vm, "use text(x, y, \"text\", color, size)");
    if (num_arg(vm, argc, a, 3, &c, 0x1f2328) || num_arg(vm, argc, a, 4, &size, 16) ||
        num_arg(vm, argc, a, 5, &bold, 0)) return -1;
    t = oms_to_text(a[2]);
    w = font_draw(&g_win.r, t, (int)x, (int)y, (int)size, bold != 0 ? FONT_BOLD : FONT_REGULAR, col(c));
    free(t);
    g_win.dirty = 1;
    *ret = oms_num(w);
    return 0;
}

static int n_textw(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double size, bold;
    char *t;
    if (argc < 1) return oms_error(vm, "use textw(\"text\", size)");
    if (num_arg(vm, argc, a, 1, &size, 16) || num_arg(vm, argc, a, 2, &bold, 0)) return -1;
    t = oms_to_text(a[0]);
    *ret = oms_num(font_width(t, (int)size, bold != 0 ? FONT_BOLD : FONT_REGULAR));
    free(t);
    return 0;
}

static int n_image(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    const char *in = argc > 0 ? oms_str_of(a[0], NULL) : NULL;
    char path[PATH_MAX];
    double x, y, w, h;
    struct img_cache *im = NULL;
    int i, j;
    if (need_win(vm)) return -1;
    if (!in) return oms_error(vm, "use image(\"file.png\", x, y, width, height)");
    if (num_arg(vm, argc, a, 1, &x, 0) || num_arg(vm, argc, a, 2, &y, 0) ||
        num_arg(vm, argc, a, 3, &w, -1) || num_arg(vm, argc, a, 4, &h, -1)) return -1;
    /* pictures the app carries, in your folders or OmniOS's own; reading
     * them needs no permission */
    {
        uint32_t plen;
        const unsigned char *pd = pkg_file(in, &plen);
        if (pd)
            snprintf(path, sizeof(path), "app:%s", in);
        else if (strncmp(in, "/usr/share/omnios/", 18) == 0)
            snprintf(path, sizeof(path), "%s", in);
        else if (!path_ok(vm, in, path, sizeof(path)))
            return -1;
    }
    for (i = 0; i < g_nimg; i++)
        if (!strcmp(g_img[i].path, path))
            im = &g_img[i];
    if (!im) {
        int iw, ih, comp;
        uint32_t plen = 0;
        const unsigned char *pd = strncmp(path, "app:", 4) == 0 ? pkg_file(in, &plen) : NULL;
        unsigned char *px = pd ? stbi_load_from_memory(pd, (int)plen, &iw, &ih, &comp, 4)
                               : stbi_load(path, &iw, &ih, &comp, 4);
        if (!px) return oms_error(vm, "can't read the picture '%s'", in);
        if (g_nimg == 16) { free(g_img[0].px); memmove(g_img, g_img + 1, sizeof(g_img[0]) * 15); g_nimg--; }
        im = &g_img[g_nimg++];
        snprintf(im->path, sizeof(im->path), "%s", path);
        im->w = iw;
        im->h = ih;
        im->px = malloc((size_t)iw * (size_t)ih * 4);
        for (j = 0; j < iw * ih && im->px; j++)
            im->px[j] = (uint32_t)px[j * 4 + 3] << 24 | (uint32_t)px[j * 4] << 16 |
                        (uint32_t)px[j * 4 + 1] << 8 | px[j * 4 + 2];
        stbi_image_free(px);
    }
    if (w <= 0) w = im->w;
    if (h <= 0) h = im->h;
    for (j = 0; j < (int)h; j++)
        for (i = 0; i < (int)w; i++) {
            int sx = (int)((long)i * im->w / (int)w), sy = (int)((long)j * im->h / (int)h);
            uint32_t p = im->px ? im->px[(size_t)sy * (size_t)im->w + (size_t)sx] : 0;
            th_px(&g_win.r, (int)x + i, (int)y + j, p & 0xffffff, p >> 24);
        }
    g_win.dirty = 1;
    *ret = oms_nil();
    return 0;
}

static int n_present(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    (void)argc; (void)a;
    if (need_win(vm)) return -1;
    if (!g_win.closed)
        win_show();
    g_win.dirty = 0;
    *ret = oms_nil();
    return 0;
}

static const char *key_name(int k)
{
    switch (k) {
    case 103: return "up";      case 108: return "down";
    case 105: return "left";    case 106: return "right";
    case 28:  return "enter";   case 57:  return "space";
    case 1:   return "escape";  case 14:  return "backspace";
    case 15:  return "tab";     case 111: return "delete";
    default:  return "";
    }
}

/* the next event (waits up to ms; no value = until one comes), or nil */
static int n_event(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double ms;
    struct omni_client_event e;
    oms_value m;
    long deadline;
    struct timespec ts;
    if (need_win(vm) || num_arg(vm, argc, a, 0, &ms, -1)) return -1;
    if (g_win.dirty && !g_win.closed) {                /* show what was drawn */
        win_show();
        g_win.dirty = 0;
    }
    if (g_win.closed) {
        /* the user closed the window: say so once, then the program ends */
        if (g_win.told) {
            oms_exit(vm, 0);
            *ret = oms_nil();
            return 0;
        }
        g_win.told = 1;
        m = oms_map_new(vm);
        oms_map_set(vm, m, "type", oms_cstr(vm, "close"));
        *ret = m;
        return 0;
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    deadline = (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + (long)ms;
    for (;;) {
        int r = omni_client_poll(&g_win.c, &e), left;
        if (r < 0) { g_win.closed = 1; e.type = 3; r = 1; }
        if (r > 0) {
            const char *type = e.type == 1 ? (e.pressed ? "key" : NULL) : e.type == 2 ? (e.pressed ? "click" : NULL)
                             : e.type == 3 ? "close" : e.type == 4 ? "wheel" : e.type == 5 ? "move" : NULL;
            if (!type)
                continue;
            if (e.type == 3)
                g_win.closed = g_win.told = 1;
            m = oms_map_new(vm);
            oms_map_set(vm, m, "type", oms_cstr(vm, type));
            if (e.type == 1) {
                char ch[2] = { (unsigned char)e.text >= 32 ? e.text : 0, 0 };
                oms_map_set(vm, m, "key", oms_num(e.key));
                oms_map_set(vm, m, "name", oms_cstr(vm, ch[0] ? (e.key == 57 ? "space" : ch) : key_name(e.key)));
                oms_map_set(vm, m, "char", oms_cstr(vm, ch));
            } else if (e.type == 2 || e.type == 4 || e.type == 5) {
                oms_map_set(vm, m, "x", oms_num(e.x));
                oms_map_set(vm, m, "y", oms_num(e.y));
                if (e.type == 2) oms_map_set(vm, m, "button", oms_num(e.key));
                if (e.type == 4) oms_map_set(vm, m, "dir", oms_cstr(vm, e.key == 4 ? "up" : e.key == 5 ? "down" : e.key == 6 ? "left" : "right"));
            }
            *ret = m;
            return 0;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        left = ms < 0 ? -1 : (int)(deadline - ((long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
        if (ms >= 0 && left <= 0) {
            *ret = oms_nil();
            return 0;
        }
        {
            struct pollfd pf = { g_win.c.fd, POLLIN, 0 };
            if (poll(&pf, 1, left) < 0 && errno != EINTR) {
                *ret = oms_nil();
                return 0;
            }
        }
    }
}

/* rgb(r, g, b) or rgb(r, g, b, alpha): alpha 0 (clear) .. 255 (solid) */
static int n_rgb(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double r, g, b, al;
    if (num_arg(vm, argc, a, 0, &r, NAN) || num_arg(vm, argc, a, 1, &g, NAN) ||
        num_arg(vm, argc, a, 2, &b, NAN) || num_arg(vm, argc, a, 3, &al, 255))
        return -1;
#define C8(v) ((v) < 0 ? 0 : (v) > 255 ? 255 : (int)(v))
    *ret = oms_num((double)((uint32_t)(255 - C8(al)) << 24 |
                            (uint32_t)(C8(r) << 16 | C8(g) << 8 | C8(b))));
#undef C8
    return 0;
}

/* date(): the local date and time as a map (year, month, day, hour,
 * minute, second, weekday 0 = Sunday, yearday), or of time t: date(t) */
static int n_date(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    double t;
    time_t tt;
    struct tm tmv;
    oms_value m;
    static const char *const days[7] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                         "Thursday", "Friday", "Saturday" };
    static const char *const months[12] = { "January", "February", "March", "April", "May",
                                            "June", "July", "August", "September", "October",
                                            "November", "December" };
    if (num_arg(vm, argc, a, 0, &t, (double)time(NULL))) return -1;
    tt = (time_t)t;
    localtime_r(&tt, &tmv);
    m = oms_map_new(vm);
    oms_map_set(vm, m, "year", oms_num(tmv.tm_year + 1900));
    oms_map_set(vm, m, "month", oms_num(tmv.tm_mon + 1));
    oms_map_set(vm, m, "day", oms_num(tmv.tm_mday));
    oms_map_set(vm, m, "hour", oms_num(tmv.tm_hour));
    oms_map_set(vm, m, "minute", oms_num(tmv.tm_min));
    oms_map_set(vm, m, "second", oms_num(tmv.tm_sec));
    oms_map_set(vm, m, "weekday", oms_num(tmv.tm_wday));
    oms_map_set(vm, m, "yearday", oms_num(tmv.tm_yday + 1));
    oms_map_set(vm, m, "dayname", oms_cstr(vm, days[tmv.tm_wday % 7]));
    oms_map_set(vm, m, "monthname", oms_cstr(vm, months[tmv.tm_mon % 12]));
    *ret = m;
    return 0;
}

/* resource("name"): the text of a file the app carries, or nil */
static int n_resource(struct oms_vm *vm, int argc, oms_value *a, oms_value *ret)
{
    const char *name = argc > 0 ? oms_str_of(a[0], NULL) : NULL;
    const unsigned char *d;
    uint32_t len;
    if (!name) return oms_error(vm, "use resource(\"name\")");
    d = pkg_file(name, &len);
    *ret = d ? oms_str(vm, (const char *)d, len) : oms_nil();
    return 0;
}

static void define_host(struct oms_vm *vm, int argc, char **argv)
{
    static const struct { const char *n; oms_native f; } host[] = {
        { "read", n_read }, { "write", n_write }, { "append", n_append }, { "exists", n_exists },
        { "listdir", n_listdir }, { "mkdir", n_mkdir }, { "remove", n_remove },
        { "fetch", n_fetch }, { "run", n_run }, { "window", n_window }, { "clear", n_clear },
        { "rect", n_rect }, { "box", n_box }, { "rrect", n_rrect }, { "circle", n_circle },
        { "line", n_line }, { "text", n_text }, { "textw", n_textw }, { "image", n_image },
        { "present", n_present }, { "event", n_event }, { "rgb", n_rgb },
        { "resource", n_resource }, { "date", n_date },
    };
    oms_value l = oms_list_new(vm);
    size_t i;
    int k;
    for (i = 0; i < sizeof(host) / sizeof(host[0]); i++)
        oms_define(vm, host[i].n, host[i].f);
    for (k = 0; k < argc; k++)
        oms_list_push(vm, l, oms_cstr(vm, argv[k]));
    oms_set_global(vm, "args", l);
    oms_set_global(vm, "HOME", oms_cstr(vm, g_home));
    /* GLASS: the colour of the window's glass (clear(GLASS, x, y, w, h)
     * brings it back), white in an ordinary window */
    {
        uint32_t g = !g_man.glass[0] ? 0xffffffu
                   : !strcmp(g_man.glass, "dark") ? GLASS_DARK_BG : GLASS_LIGHT_BG;
        if (g_man.glass[0])                         /* 0xAARRGGBB -> colour value */
            g = (255 - (g >> 24)) << 24 | (g & 0xffffff);
        oms_set_global(vm, "GLASS", oms_num((double)g));
    }
}

/* ---- commands -------------------------------------------------------------------------- */
static int defender_ok(const char *path)
{
    pid_t pid;
    int st = 0;
    if (getenv("OMX_NO_SCAN") || access("/usr/bin/omnios-defender", X_OK) != 0)
        return 1;
    pid = fork();
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        execl("/usr/bin/omnios-defender", "omnios-defender", "--scan", path, (char *)NULL);
        _exit(127);
    }
    if (pid < 0 || waitpid(pid, &st, 0) < 0)
        return 1;
    return !(WIFEXITED(st) && WEXITSTATUS(st) == 1);
}

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (g_gui_console) {
        con_err(NULL, msg, strlen(msg));
        con_err(NULL, "\n", 1);
        con_wait_close();
    } else {
        fprintf(stderr, "omni: %s\n", msg);
    }
}

static int load_program(struct oms_vm *vm, const char *path)
{
    size_t n;
    char *b = slurp(path, &n), err[700];
    if (!b) {
        fail("can't open %s: %s", path, strerror(errno));
        return -1;
    }
    if (omni_pkg_is(b, n)) {                            /* an .omni app */
        const unsigned char *code, *bin;
        size_t ncode, nbin;
        if (omni_parse((unsigned char *)b, n, &g_man, &code, &ncode, &bin, &nbin,
                       NULL, NULL, err, sizeof(err)) < 0) {
            fail("OmniOS won't run %s: %s.", path, err);
            free(b);
            return -1;
        }
        if (bin) {                      /* native apps are handled in cmd_run */
            fail("%s is a native app and can't be read as a script.", path);
            free(b);
            return -1;
        }
        sha256_hex(b, n, g_hash);
        oms_set_name(vm, g_man.source[0] ? g_man.source : path);
        if (oms_load(vm, code, ncode, err, sizeof(err)) < 0) {
            fail("can't run %s: %s.", path, err);
            free(b);
            return -1;
        }
        g_pkg = (unsigned char *)b;                 /* resource(), image() */
        g_npkg = n;
        pkg_icon_load();
        return 0;
    }
    if (n >= 8 && memcmp(b, OMX_MAGIC, 8) == 0) {      /* an older .omx */
        const unsigned char *code;
        size_t ncode;
        if (omx_parse((unsigned char *)b, n, &g_man, &code, &ncode, err, sizeof(err)) < 0) {
            fail("OmniOS won't run %s: %s.", path, err);
            free(b);
            return -1;
        }
        sha256_hex(b, n, g_hash);
        oms_set_name(vm, g_man.source[0] ? g_man.source : path);
        if (oms_load(vm, code, ncode, err, sizeof(err)) < 0) {
            fail("can't run %s: %s.", path, err);
            free(b);
            return -1;
        }
    } else {                                            /* source */
        manifest_from_source(b, path, &g_man);
        sha256_hex(b, n, g_hash);
        if (oms_compile(vm, b, path, err, sizeof(err)) < 0) {
            fail("%s", err);
            free(b);
            return -1;
        }
    }
    free(b);
    return 0;
}

static int exec_native(const char *path, unsigned char *pkg, const unsigned char *bin,
                       size_t nbin, int argc, char **argv);

static int cmd_run(const char *path, int argc, char **argv)
{
    struct oms_io io = { con_write, con_err, con_read, NULL };
    int r;
    if (!defender_ok(path)) {
        fail("OmniOS Defender found a threat in %s and stopped it.", path);
        return 1;
    }
    {                                   /* a native app (BIN chunk): run that */
        size_t n;
        char *b = slurp(path, &n), err[700];
        if (b && omni_pkg_is(b, n)) {
            const unsigned char *code, *bin = NULL, *src = NULL;
            size_t ncode, nbin = 0, nsrc = 0;
            if (omni_parse((unsigned char *)b, n, &g_man, &code, &ncode, &bin, &nbin,
                           &src, &nsrc, err, sizeof(err)) < 0) {
                fail("OmniOS won't run %s: %s.", path, err);
                free(b);
                return 1;
            }
            if (bin)
                return exec_native(path, (unsigned char *)b, bin, nbin, argc, argv);
            if (src && nsrc > 0) {
                const char *lang = g_man.language[0] ? g_man.language : "python";
                const char *interp = NULL;
                char tmp[256];
                FILE *f;
                int i;
                if (!strcasecmp(lang, "python") || !strcasecmp(lang, "python3"))
                    interp = "/usr/bin/python3";
                else if (!strcasecmp(lang, "ruby"))
                    interp = "/usr/bin/ruby";
                else if (!strcasecmp(lang, "perl"))
                    interp = "/usr/bin/perl";
                else if (!strcasecmp(lang, "shell") || !strcasecmp(lang, "sh") ||
                         !strcasecmp(lang, "bash"))
                    interp = "/bin/sh";
                if (!interp || access(interp, X_OK) != 0) {
                    fprintf(stderr, "omni: no interpreter for language '%s' (%s)\n",
                            lang, interp ? interp : "unknown");
                    free(b);
                    return 1;
                }
                snprintf(tmp, sizeof(tmp), "/tmp/omni-src-%d", (int)getpid());
                f = fopen(tmp, "wb");
                if (!f || fwrite(src, 1, nsrc, f) != nsrc) {
                    if (f) fclose(f);
                    unlink(tmp);
                    fail("can't extract %s", path);
                    free(b);
                    return 1;
                }
                fclose(f);
                chmod(tmp, 0755);
                {
                    char **av = calloc((size_t)argc + 2, sizeof(char *));
                    av[0] = (char *)tmp;
                    for (i = 1; i < argc; i++)
                        av[i] = argv[i];
                    av[argc] = NULL;
                    execv(interp, av);
                    fail("can't run %s: %s", interp, strerror(errno));
                }
                unlink(tmp);
                free(b);
                return 1;
            }
        }
        free(b);
    }
    g_vm = oms_new();
    if (!g_vm)
        return 1;
    oms_set_io(g_vm, &io);
    if (load_program(g_vm, path) < 0)
        return 1;
    define_host(g_vm, argc, argv);
    r = oms_run(g_vm);
    /* a window it drew in stays until the user closes it */
    if (g_win.open && !g_win.closed) {
        if (g_win.dirty)
            win_show();
        for (;;) {
            struct omni_client_event e;
            struct pollfd pf = { g_win.c.fd, POLLIN, 0 };
            int k;
            if (poll(&pf, 1, -1) < 0 && errno != EINTR)
                break;
            while ((k = omni_client_poll(&g_win.c, &e)) > 0)
                if (e.type == 3)
                    goto done;
            if (k < 0)
                break;
        }
    }
done:
    if (g_gui_console && g_con.open)
        con_wait_close();
    return r;
}

/* a growing byte buffer, for writing apps */
struct obuf { unsigned char *p; size_t n, cap; int bad; };

static void ob_put(struct obuf *o, const void *d, size_t n)
{
    if (o->bad)
        return;
    if (o->n + n > o->cap) {
        size_t cap = o->cap ? o->cap : 65536;
        unsigned char *np;
        while (cap < o->n + n)
            cap *= 2;
        if (!(np = realloc(o->p, cap))) {
            o->bad = 1;
            return;
        }
        o->p = np;
        o->cap = cap;
    }
    memcpy(o->p + o->n, d, n);
    o->n += n;
}

static void ob_chunk(struct obuf *o, const char tag[4], const void *d, size_t n)
{
    unsigned char h[8];
    memcpy(h, tag, 4);
    put32(h + 4, (uint32_t)n);
    ob_put(o, h, 8);
    ob_put(o, d, n);
}

/* the folder part of a source path ("" for the current folder) */
static void src_dir(const char *src, char *out, size_t n)
{
    const char *slash = strrchr(src, '/');
    if (slash)
        snprintf(out, n, "%.*s/", (int)(slash - src), src);
    else
        out[0] = '\0';
}

/* the app's picture, scaled to 48 x 48 (area average), as R G B A bytes */
static int icon_from_picture(const char *path, unsigned char out[OMNI_PKG_ICON * OMNI_PKG_ICON * 4])
{
    int w, h, comp, x, y;
    unsigned char *px = stbi_load(path, &w, &h, &comp, 4);
    if (!px)
        return -1;
    for (y = 0; y < OMNI_PKG_ICON; y++)
        for (x = 0; x < OMNI_PKG_ICON; x++) {
            int x0 = x * w / OMNI_PKG_ICON, x1 = (x + 1) * w / OMNI_PKG_ICON;
            int y0 = y * h / OMNI_PKG_ICON, y1 = (y + 1) * h / OMNI_PKG_ICON, i, j;
            double r = 0, g = 0, b = 0, a = 0, cnt = 0;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            for (j = y0; j < y1 && j < h; j++)
                for (i = x0; i < x1 && i < w; i++) {
                    const unsigned char *p = px + ((size_t)j * (size_t)w + (size_t)i) * 4;
                    double al = p[3] / 255.0;
                    r += p[0] * al; g += p[1] * al; b += p[2] * al; a += al; cnt++;
                }
            {
                unsigned char *o = out + (y * OMNI_PKG_ICON + x) * 4;
                o[0] = (unsigned char)(a > 0 ? r / a + 0.5 : 0);
                o[1] = (unsigned char)(a > 0 ? g / a + 0.5 : 0);
                o[2] = (unsigned char)(a > 0 ? b / a + 0.5 : 0);
                o[3] = (unsigned char)(cnt > 0 ? a / cnt * 255 + 0.5 : 0);
            }
        }
    stbi_image_free(px);
    return 0;
}

static int write_file_atomic(const char *path, const void *d, size_t n, mode_t mode)
{
    char tmp[PATH_MAX + 16];
    FILE *f;
    int ok = 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp%d", path, (int)getpid());
    f = fopen(tmp, "wb");
    if (f) {
        ok = fwrite(d, 1, n, f) == n;
        if (fclose(f) != 0)
            ok = 0;
    }
    if (!ok) {
        unlink(tmp);
        return -1;
    }
    chmod(tmp, mode);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* a native app (BIN chunk): unpack it to /run/omni-apps and run it */
static int exec_native(const char *path, unsigned char *pkg, const unsigned char *bin,
                       size_t nbin, int argc, char **argv)
{
    char dir[64] = "/run/omni-apps", dst[160], hex[65], **av;
    int i;

    sha256_hex(bin, nbin, hex);
    snprintf(dst, sizeof(dst), "%s/%s.bin", dir, hex);
    mkdir_p(dir);
    if (access(dst, X_OK) != 0 && write_file_atomic(dst, bin, nbin, 0755) != 0) {
        fail("can't unpack %s: %s", path, strerror(errno));
        free(pkg);
        return 1;
    }
    free(pkg);
    setenv("OMNI_APP_PATH", path, 1);
    setenv("OMNI_APP_NAME", g_man.name, 1);
    av = calloc((size_t)argc + 2, sizeof(char *));
    if (!av) {
        fail("can't run %s: out of memory", path);
        return 1;
    }
    av[0] = dst;
    for (i = 1; i < argc; i++)
        av[i] = argv[i];
    av[argc] = NULL;
    execv(dst, av);
    fail("can't run %s: %s", path, strerror(errno));
    return 1;
}

/* pack BIN -o OUT.omni --name N --icon C --color #rrggbb ...: wrap a native
 * executable as a sealed .omni app (META, optional ICON, BIN, SEAL) */
static int cmd_pack(int argc, char **argv)
{
    const char *binpath = argc > 2 ? argv[2] : NULL, *out = NULL, *icon_image = NULL;
    struct manifest m;
    char mtext[2048];
    unsigned char ver[4], icon[OMNI_PKG_ICON * OMNI_PKG_ICON * 4];
    unsigned char *b;
    size_t n, ol;
    struct obuf o = { 0 };
    struct sha256 s;
    unsigned char digest[32];
    int i, r = 1;

    if (!binpath) {
        fprintf(stderr, "omni: use pack BIN -o OUT.omni --name NAME ...\n");
        return 2;
    }
    memset(&m, 0, sizeof(m));
    for (i = 3; i < argc; i++) {
        const char *opt = argv[i];
        const char *val = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(opt, "-o")) {
            if (val) out = val;
            i++;
        } else if (!strcmp(opt, "--name")) {
            if (val) snprintf(m.name, sizeof(m.name), "%s", val);
            i++;
        } else if (!strcmp(opt, "--icon")) {
            if (val) snprintf(m.icon, sizeof(m.icon), "%s", val);
            i++;
        } else if (!strcmp(opt, "--icon-image")) {
            if (val) icon_image = val;
            i++;
        } else if (!strcmp(opt, "--color")) {
            if (val) snprintf(m.color, sizeof(m.color), "%s", val);
            i++;
        } else if (!strcmp(opt, "--version")) {
            if (val) snprintf(m.version, sizeof(m.version), "%s", val);
            i++;
        } else if (!strcmp(opt, "--author")) {
            if (val) snprintf(m.author, sizeof(m.author), "%s", val);
            i++;
        } else if (!strcmp(opt, "--description")) {
            if (val) snprintf(m.description, sizeof(m.description), "%s", val);
            i++;
        } else if (!strcmp(opt, "--category")) {
            if (val) snprintf(m.category, sizeof(m.category), "%s", val);
            i++;
        } else if (!strcmp(opt, "--glass")) {
            if (val) snprintf(m.glass, sizeof(m.glass), "%s", val);
            i++;
        } else if (!strcmp(opt, "--permissions")) {
            if (val) {
                if (strstr(val, "file")) m.perms |= P_FILES;
                if (strstr(val, "net")) m.perms |= P_NETWORK;
                if (strstr(val, "system")) m.perms |= P_SYSTEM;
            }
            i++;
        } else {
            fprintf(stderr, "omni: unknown pack option %s\n", opt);
            return 2;
        }
    }
    if (!out) {
        fprintf(stderr, "omni: pack needs -o OUT.omni\n");
        return 2;
    }
    if (!m.name[0]) {                   /* default: the binary's file name */
        const char *base = strrchr(binpath, '/');
        char *dot;
        snprintf(m.name, sizeof(m.name), "%s", base ? base + 1 : binpath);
        if ((dot = strrchr(m.name, '.')) && dot != m.name)
            *dot = '\0';
    }
    {
        const char *base = strrchr(binpath, '/');
        snprintf(m.source, sizeof(m.source), "%s", base ? base + 1 : binpath);
    }
    m.rgb = omni_pkg_color(m.color);
    m.glyph = m.icon[0] ? m.icon[0] : (m.name[0] ? m.name[0] : '?');
    b = (unsigned char *)slurp(binpath, &n);
    if (!b) {
        fprintf(stderr, "omni: can't open %s: %s\n", binpath, strerror(errno));
        return 1;
    }
    if (n < 64 || b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') {
        fprintf(stderr, "omni: %s is not an ELF executable\n", binpath);
        free(b);
        return 1;
    }
    manifest_text(&m, mtext, sizeof(mtext));
    ol = strlen(out);
    if (ol > 4 && !strcmp(out + ol - 4, ".omx"))
        fprintf(stderr, "omni: note: %s is an .omni app even though its name ends in .omx\n", out);

    ob_put(&o, omni_pkg_magic, OMNI_PKG_MAGIC_LEN);
    put32(ver, OMNI_PKG_VERSION);
    ob_put(&o, ver, 4);
    ob_chunk(&o, "META", mtext, strlen(mtext));
    if (icon_image) {
        if (icon_from_picture(icon_image, icon) == 0) {
            ob_chunk(&o, "ICON", icon, sizeof(icon));
        } else {
            fprintf(stderr, "omni: can't read the icon picture %s - using the letter %c\n",
                    icon_image, m.glyph);
        }
    }
    ob_chunk(&o, "BIN", b, n);
    free(b);
    if (o.bad) {
        fprintf(stderr, "omni: out of memory\n");
        goto done;
    }
    sha_init(&s);
    sha_update(&s, o.p, o.n);
    sha_final_bin(&s, digest);
    ob_chunk(&o, "SEAL", digest, 32);
    if (o.bad || write_file_atomic(out, o.p, o.n, 0755) != 0) {
        fprintf(stderr, "omni: can't write %s: %s\n", out, strerror(errno));
        goto done;
    }
    printf("Packed %s (%zu bytes): %s\n", out, o.n, m.name);
    r = 0;
done:
    free(o.p);
    return r;
}

/* the older format: magic, version, manifest, bytecode, seal */
static int build_omx(const char *out, const char *mtext, const unsigned char *code, size_t ncode)
{
    size_t mlen = strlen(mtext), n = 20 + mlen + ncode + 32;
    unsigned char *file = malloc(n);
    struct sha256 s;
    int r;
    if (!file)
        return -1;
    memcpy(file, OMX_MAGIC, 8);
    put32(file + 8, OMX_VERSION);
    put32(file + 12, (uint32_t)mlen);
    memcpy(file + 16, mtext, mlen);
    put32(file + 16 + mlen, (uint32_t)ncode);
    memcpy(file + 20 + mlen, code, ncode);
    sha_init(&s);
    sha_update(&s, file, n - 32);
    sha_final_bin(&s, file + n - 32);
    r = write_file_atomic(out, file, n, 0755);
    if (r == 0)
        printf("Built %s (%zu bytes): %s\n", out, n, g_man.name);
    free(file);
    return r;
}

static int cmd_install(const char *path);

/* build src into out_path (NULL: src with .omni); install: then put it
 * in Start (OmniOS Code's Build does) */
static int cmd_build(const char *src, const char *out_path, const char *lang_opt, int install)
{
    char out[PATH_MAX], err[700], mtext[2048], dir[PATH_MAX];
    struct oms_vm *vm = oms_new();
    unsigned char *code, ver[4], icon[OMNI_PKG_ICON * OMNI_PKG_ICON * 4];
    size_t ncode, n, ol;
    char *b = slurp(src, &n);
    struct obuf o = { 0 };
    struct sha256 s;
    unsigned char digest[32];
    int nfiles = 0, r = 1;
    if (!b) {
        fprintf(stderr, "omni: can't open %s: %s\n", src, strerror(errno));
        return 1;
    }
    manifest_from_source(b, src, &g_man);
    if (lang_opt && *lang_opt)
        snprintf(g_man.language, sizeof(g_man.language), "%s", lang_opt);
    else if (!g_man.language[0]) {
        const char *dot = strrchr(src, '.');
        if (dot) {
            if (!strcasecmp(dot, ".py")) snprintf(g_man.language, sizeof(g_man.language), "python");
            else if (!strcasecmp(dot, ".rb")) snprintf(g_man.language, sizeof(g_man.language), "ruby");
            else if (!strcasecmp(dot, ".pl")) snprintf(g_man.language, sizeof(g_man.language), "perl");
            else if (!strcasecmp(dot, ".sh")) snprintf(g_man.language, sizeof(g_man.language), "shell");
            else snprintf(g_man.language, sizeof(g_man.language), "omniscript");
        } else
            snprintf(g_man.language, sizeof(g_man.language), "omniscript");
    }
    if (strcasecmp(g_man.language, "omniscript") == 0) {
        if (oms_compile(vm, b, src, err, sizeof(err)) < 0) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        oms_save(vm, &code, &ncode);
    } else {
        code = (unsigned char *)b;
        ncode = n;
    }
    manifest_text(&g_man, mtext, sizeof(mtext));
    if (out_path)
        snprintf(out, sizeof(out), "%s", out_path);
    else {
        char *dot;
        snprintf(out, sizeof(out), "%s", src);
        dot = strrchr(out, '.');
        if (dot && !strchr(dot, '/'))
            *dot = '\0';
        snprintf(out + strlen(out), sizeof(out) - strlen(out), ".omni");
    }
    ol = strlen(out);
    if (ol > 4 && !strcmp(out + ol - 4, ".omx")) {      /* asked for the old kind */
        r = build_omx(out, mtext, code, ncode) == 0 ? 0 : 1;
        if (r)
            fprintf(stderr, "omni: can't write %s: %s\n", out, strerror(errno));
        goto done;
    }

    src_dir(src, dir, sizeof(dir));
    ob_put(&o, omni_pkg_magic, OMNI_PKG_MAGIC_LEN);
    put32(ver, OMNI_PKG_VERSION);
    ob_put(&o, ver, 4);
    ob_chunk(&o, "META", mtext, strlen(mtext));
    if (g_build.icon_file[0]) {                         /* the app's picture */
        char ipath[PATH_MAX * 2];
        snprintf(ipath, sizeof(ipath), "%s%s", g_build.icon_file[0] == '/' ? "" : dir,
                 g_build.icon_file);
        if (icon_from_picture(ipath, icon) == 0)
            ob_chunk(&o, "ICON", icon, sizeof(icon));
        else {                              /* still an app: with its letter */
            fprintf(stderr, "omni: can't read the icon picture %s - using the letter %c\n",
                    ipath, g_man.glyph);
            g_build.icon_file[0] = '\0';
        }
    }
    if (strcasecmp(g_man.language, "omniscript") == 0)
        ob_chunk(&o, "CODE", code, ncode);
    else
        ob_chunk(&o, "SRC", (const void *)code, ncode);
    if (g_build.include[0]) {                           /* files it carries */
        char list[1024], *tok, *save = NULL;
        snprintf(list, sizeof(list), "%s", g_build.include);
        for (tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            char fpath[PATH_MAX * 2], *data;
            const char *base;
            size_t fn, nl;
            unsigned char *chunk;
            while (*tok == ' ')
                tok++;
            nl = strlen(tok);
            while (nl && tok[nl - 1] == ' ')
                tok[--nl] = '\0';
            if (!*tok)
                continue;
            snprintf(fpath, sizeof(fpath), "%s%s", tok[0] == '/' ? "" : dir, tok);
            if (!(data = slurp(fpath, &fn))) {
                fprintf(stderr, "omni: can't read %s (listed in include)\n", fpath);
                goto done;
            }
            base = strrchr(tok, '/');
            base = base ? base + 1 : tok;
            nl = strlen(base);
            chunk = malloc(2 + nl + fn);
            if (!chunk) {
                free(data);
                goto done;
            }
            chunk[0] = (unsigned char)(nl >> 8);
            chunk[1] = (unsigned char)nl;
            memcpy(chunk + 2, base, nl);
            memcpy(chunk + 2 + nl, data, fn);
            ob_chunk(&o, "FILE", chunk, 2 + nl + fn);
            free(chunk);
            free(data);
            nfiles++;
        }
    }
    if (o.bad) {
        fprintf(stderr, "omni: out of memory\n");
        goto done;
    }
    sha_init(&s);                                       /* the seal, last */
    sha_update(&s, o.p, o.n);
    sha_final_bin(&s, digest);
    ob_chunk(&o, "SEAL", digest, 32);
    if (o.bad || write_file_atomic(out, o.p, o.n, 0755) != 0) {
        fprintf(stderr, "omni: can't write %s: %s\n", out, strerror(errno));
        goto done;
    }
    printf("Built %s (%zu bytes): %s", out, o.n, g_man.name);
    if (g_build.icon_file[0])
        printf(", with its picture");
    if (nfiles)
        printf(", carrying %d file%s", nfiles, nfiles == 1 ? "" : "s");
    printf("\n");
    fflush(stdout);
    r = install ? cmd_install(out) : 0;
done:
    free(o.p);
    free(code);
    free(b);
    oms_free(vm);
    return r;
}

static int cmd_check(const char *src)
{
    char err[700];
    size_t n;
    char *b = slurp(src, &n);
    struct oms_vm *vm = oms_new();
    int r;
    if (!b) {
        fprintf(stderr, "omni: can't open %s\n", src);
        return 1;
    }
    r = oms_compile(vm, b, src, err, sizeof(err));
    if (r < 0)
        fprintf(stderr, "%s\n", err);
    else
        printf("%s: no errors\n", src);
    free(b);
    oms_free(vm);
    return r < 0 ? 1 : 0;
}

static int cmd_info(const char *path)
{
    size_t n, ncode, nbin = 0;
    char *b = slurp(path, &n), err[300], hex[65];
    const unsigned char *code, *bin = NULL;
    int k, app, native = 0;
    if (!b) {
        fprintf(stderr, "omni: can't open %s\n", path);
        return 1;
    }
    app = omni_pkg_is(b, n);
    if ((app ? omni_parse((unsigned char *)b, n, &g_man, &code, &ncode, &bin, &nbin,
                          NULL, NULL, err, sizeof(err))
             : omx_parse((unsigned char *)b, n, &g_man, &code, &ncode, err, sizeof(err))) < 0) {
        printf("%s: %s\n", path, err);
        free(b);
        return 1;
    }
    native = app && bin != NULL;
    sha256_hex(b, n, hex);
    printf("%s: %s\n  name: %s\n", app ? "OmniOS app" : "OmniOS executable (.omx)", path,
           g_man.name);
    if (g_man.description[0]) printf("  description: %s\n", g_man.description);
    if (g_man.version[0]) printf("  version: %s\n", g_man.version);
    if (g_man.author[0]) printf("  author: %s\n", g_man.author);
    if (g_man.glass[0]) printf("  window: %s glass\n", g_man.glass);
    printf("  permissions:");
    if (!g_man.perms) printf(" none");
    for (k = 1; k <= P_SYSTEM; k <<= 1)
        if (g_man.perms & k) printf(" %s", perm_name(k));
    if (native)
        printf("\n  program: %zu bytes of native code\n", nbin);
    else
        printf("\n  program: %zu bytes of bytecode\n", ncode);
    if (app) {
        const unsigned char *d;
        uint32_t len;
        printf("  icon: %s\n", omni_pkg_chunk((unsigned char *)b, n, "ICON", 0, &d, &len) == 0
                                 ? "a picture (48 x 48)" : g_man.icon[0] ? g_man.icon : "-");
        for (k = 0; omni_pkg_chunk((unsigned char *)b, n, "FILE", k, &d, &len) == 0; k++) {
            uint32_t nl = len >= 2 ? (uint32_t)d[0] << 8 | d[1] : 0;
            if (nl + 2 <= len)
                printf("  carries: %.*s (%u bytes)\n", (int)nl, d + 2, len - 2 - nl);
        }
    }
    printf("  seal: intact (SHA-256 %s)\n", hex);
    free(b);
    return 0;
}

/* ---- installed apps: the Apps folder (Start lists what is in it) ------------------- */
static int cmd_install(const char *path)
{
    size_t n, ncode, nbin;
    char *b = slurp(path, &n), err[300], dir[PATH_MAX], dest[PATH_MAX * 2];
    const char *base = strrchr(path, '/');
    const unsigned char *code, *bin;
    if (!b) {
        fprintf(stderr, "omni: can't open %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (omni_parse((unsigned char *)b, n, &g_man, &code, &ncode, &bin, &nbin,
                   NULL, NULL, err, sizeof(err)) < 0) {
        fprintf(stderr, "omni: won't install %s: %s\n", path, err);
        free(b);
        return 1;
    }
    if (!defender_ok(path)) {
        fprintf(stderr, "omni: OmniOS Defender found a threat in %s\n", path);
        free(b);
        return 1;
    }
    omni_pkg_user_dir(dir, sizeof(dir));
    mkdir_p(dir);
    base = base ? base + 1 : path;
    snprintf(dest, sizeof(dest), "%s/%s%s", dir, base,
             strlen(base) > 5 && !strcmp(base + strlen(base) - 5, ".omni") ? "" : ".omni");
    if (strcmp(dest, path) != 0 && write_file_atomic(dest, b, n, 0755) != 0) {
        fprintf(stderr, "omni: can't write %s: %s\n", dest, strerror(errno));
        free(b);
        return 1;
    }
    printf("Installed %s: it's in Start (%s)\n", g_man.name, dest);
    free(b);
    return 0;
}

/* the installed app called name (file name or app name) */
static int find_installed(const char *name, char *out, size_t on)
{
    char dir[PATH_MAX];
    DIR *d;
    struct dirent *de;
    int found = 0;
    omni_pkg_user_dir(dir, sizeof(dir));
    if (!(d = opendir(dir)))
        return 0;
    while (!found && (de = readdir(d)) != NULL) {
        char p[PATH_MAX * 2], stem[256];
        struct omni_pkg_info info;
        size_t l = strlen(de->d_name);
        if (l < 6 || strcmp(de->d_name + l - 5, ".omni"))
            continue;
        snprintf(stem, sizeof(stem), "%.*s", (int)(l - 5), de->d_name);
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (!strcasecmp(de->d_name, name) || !strcasecmp(stem, name))
            found = 1;
        else if (omni_pkg_read_info(p, &info) == 0) {
            found = !strcasecmp(info.name, name);
            omni_pkg_free(&info);
        }
        if (found)
            snprintf(out, on, "%s", p);
    }
    closedir(d);
    return found;
}

static int cmd_remove(const char *name)
{
    char p[PATH_MAX * 2];
    if (!find_installed(name, p, sizeof(p))) {
        fprintf(stderr, "omni: no app called %s in your Apps folder\n", name);
        return 1;
    }
    if (unlink(p) != 0) {
        fprintf(stderr, "omni: can't remove %s: %s\n", p, strerror(errno));
        return 1;
    }
    printf("Removed %s\n", p);
    return 0;
}

static int list_dir(const char *dir, const char *where)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    int n = 0;
    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL) {
        char p[PATH_MAX * 2];
        struct omni_pkg_info info;
        size_t l = strlen(de->d_name);
        if (l < 6 || strcmp(de->d_name + l - 5, ".omni"))
            continue;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (omni_pkg_read_info(p, &info) != 0)
            continue;
        printf("  %-22s %-8s %-10s %s\n", info.name, info.version[0] ? info.version : "-",
               where, p);
        omni_pkg_free(&info);
        n++;
    }
    closedir(d);
    return n;
}

static int cmd_list(void)
{
    char dir[PATH_MAX];
    int n;
    omni_pkg_user_dir(dir, sizeof(dir));
    printf("  %-22s %-8s %-10s %s\n", "APP", "VERSION", "WHERE", "FILE");
    n = list_dir(dir, "yours");
    n += list_dir(OMNI_PKG_SYS_DIR, "OmniOS");
    if (!n)
        printf("  (no apps yet: omni build app.oms, then omni install app.omni)\n");
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
        "omni: OmniOS's app runner\n"
        "  omni run FILE [ARGS]        run an app (.omni, .omx) or OmniScript source (.oms)\n"
        "  omni build SRC [-o OUT] [--lang L] [--install]\n"
        "                              build an OmniOS app (SRC.omni); L = omniscript (default),\n"
        "                              python, ruby, perl, shell (source embedded as SRC)\n"
        "  omni pack BIN -o OUT.omni --name NAME [--icon C] [--color #rrggbb]\n"
        "            [--version V] [--author A] [--description D] [--category C]\n"
        "            [--icon-image FILE.png] [--glass light|dark] [--permissions list]\n"
        "                              wrap a native program as an OmniOS app\n"
        "  omni check SRC.oms          look for mistakes without running\n"
        "  omni info FILE              what an app is and what it may do\n"
        "  omni install FILE.omni      add an app to Start (your Apps folder)\n"
        "  omni remove NAME            take an app out of Start\n"
        "  omni list                   the apps in Start\n");
}

int main(int argc, char **argv)
{
    const char *home = getenv("HOME");
    snprintf(g_home, sizeof(g_home), "%s", home && *home && strcmp(home, "/") ? home : "/root");
    signal(SIGPIPE, SIG_IGN);
    font_init();
    g_gui_console = getenv("OMNI_DESKTOP") && !(getenv("OMX_CONSOLE") && !strcmp(getenv("OMX_CONSOLE"), "0"));
    if (argc < 2) {
        usage();
        return 2;
    }
    if (!strcmp(argv[1], "run") && argc >= 3)
        return cmd_run(argv[2], argc - 2, argv + 2);
    if (!strcmp(argv[1], "build") && argc >= 3) {
        const char *out = NULL, *lang = NULL;
        int i, install = 0;
        for (i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc)
                out = argv[++i];
            else if (!strcmp(argv[i], "--install"))
                install = 1;
            else if ((!strcmp(argv[i], "--lang") || !strcmp(argv[i], "--language")) && i + 1 < argc)
                lang = argv[++i];
        }
        return cmd_build(argv[2], out, lang, install);
    }
    if (!strcmp(argv[1], "pack") && argc >= 3)
        return cmd_pack(argc, argv);
    if (!strcmp(argv[1], "check") && argc >= 3)
        return cmd_check(argv[2]);
    if (!strcmp(argv[1], "info") && argc >= 3)
        return cmd_info(argv[2]);
    if (!strcmp(argv[1], "install") && argc >= 3)
        return cmd_install(argv[2]);
    if ((!strcmp(argv[1], "remove") || !strcmp(argv[1], "uninstall")) && argc >= 3)
        return cmd_remove(argv[2]);
    if (!strcmp(argv[1], "list"))
        return cmd_list();
    if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
        usage();
        return 0;
    }
    /* omx FILE [ARGS]: the kernel's way (binfmt_misc), or by hand */
    return cmd_run(argv[1], argc - 1, argv + 1);
}
