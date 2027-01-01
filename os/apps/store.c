/*
 * OmniOS — os/apps/store.c
 *
 * App Store: discover the OmniOS app catalog, read an app's page, get
 * (install), open and remove apps. Installed apps appear in the Start menu
 * straight away (the desktop re-reads the catalog state every time the menu
 * opens, and lists the .omni files in the user's Apps folder). System apps
 * are always installed.
 *
 * Core system apps are built into /usr/bin. The other apps are .omni
 * packages published in the repository's store/ folder (see
 * /etc/omnios-store.conf): the listing itself is fetched at run time from
 * <store url>/apps.json, so the App Store adds new apps without a new
 * image and every app's icon comes with it. Get downloads <id>.omni to
 * /tmp/omnios-store with wget, then "omx install" checks its seal and with
 * OmniOS Defender and copies it into the user's Apps folder. Removing one
 * deletes that file; apps that are installed in the Apps folder without
 * being in apps.json (sideloaded .omni files) are listed under Installed
 * too. Whether a package is installed is simply whether its file is there.
 *
 * Mouse: click to select; click a Get/Open/Install button for the primary
 *        action; click a card (or the hero) for the app's page; the wheel or
 *        the scrollbar moves the list. Search with the box at the top right
 *        (or press / or Ctrl+F).
 * Keys:  arrows select, Home/End, PgUp/PgDn, Enter opens the selected app's
 *        page, Space gets (installs) or removes it, Delete removes, R
 *        retries loading the catalog after a failure, Esc (or Backspace)
 *        leaves a page, Esc clears or leaves the search, D opens the debug log,
 *        and Esc on the main view closes the window.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

#include "../gui/catalog.h"
#include "../gui/client.h"
#include "../gui/omnipkg.h"
#include "../gui/wm.h"          /* OMNI_WM_TITLE_H, OMNI_TASKBAR_H */
#include "../lib/json.h"        /* the App Store's catalog.json */

#define WIN_W        960
#define WIN_H        660
#define TOP_H        68
#define SIDE_W       200
#define FOOT_H       30
#define PAD          24
#define INNER_X      (SIDE_W + PAD)
#define INNER_W      (WIN_W - INNER_X - PAD)

#define GRID_COLS    3
#define CARD_GAP     14
#define CARD_W       ((INNER_W - (GRID_COLS - 1) * CARD_GAP) / GRID_COLS)
#define CARD_H       144

#define HERO_Y       (TOP_H + 16)
#define HERO_H       140
#define HERO_W       INNER_W
#define HERO_TW      440
#define DISCOVER_GRID_Y (HERO_Y + HERO_H + 42)

#define LIST_TOP     (TOP_H + 54)
#define ROW_H        64
#define ROW_GAP      6

#define SCROLL_W     6
#define SCROLL_X     (WIN_W - 16)

#define SIDE_START   (TOP_H + 12)
#define SIDE_ENTRY_H 36
#define SIDE_STEP    40
#define SIDE_LABEL_Y (SIDE_START + 2 * SIDE_STEP + 6)
#define SIDE_CAT_Y   (SIDE_LABEL_Y + 18)

#define DETAIL_TOP      (TOP_H + 66)
#define DETAIL_TX       (INNER_X + 96 + 24)
#define DETAIL_TW       (INNER_X + INNER_W - DETAIL_TX)
#define DETAIL_ACTION_Y (DETAIL_TOP + 112)
#define DETAIL_DIV_Y    (DETAIL_TOP + 166)
#define DETAIL_ABOUT_Y  (DETAIL_TOP + 186)
#define DETAIL_CARD_Y   (DETAIL_TOP + 244)

#define STORE_DL_MS  12000LL     /* download bar fills to 85% in 12 s   */
#define STORE_TMP_DIR "/tmp/omnios-store"
#define STORE_CATALOG STORE_TMP_DIR "/catalog.json"
#define STORE_CONF   "/etc/omnios-store.conf"
#define STORE_URL_DEF "https://raw.githubusercontent.com/OmniNodeCo/OmniOS/dev/store"
#define STORE_MAX_APPS 64         /* system + catalog.txt + sideloaded apps */

/* opaque colours */
#define C_TOP_A      0x1d4ed8
#define C_TOP_B      0x2563eb
#define C_TOPBAR_DIM 0xbfdbfe
#define C_SIDE_BG    0xf1f5f9
#define C_SIDE_LINE  0xe2e8f0
#define C_BG         0xf5f7fb
#define C_CARD       0xffffff
#define C_BORDER     0xe2e8f0
#define C_INK        0x0f172a
#define C_TEXT       0x1e293b
#define C_DIM        0x64748b
#define C_MUTE       0x94a3b8
#define C_BLUE       0x2563eb
#define C_BLUE_DARK  0x1d4ed8
#define C_BLUE_TINT  0xdbeafe
#define C_BLUE_TINT2 0xbfdbfe
#define C_BLUE_SOFT  0xeff6ff
#define C_HOVER_FILL 0xf8fbff
#define C_DISABLED   0xe2e8f0
#define C_DISABLED_TX 0x94a3b8
#define C_FOOT_BG    0xeef2f8
#define C_FOOT_LINE  0xdde5f0
#define C_DANGER     0xdc2626
#define C_DANGER_BD  0xfecaca
#define C_DANGER_BG  0xfef2f2
#define C_GREEN      0x22c55e
#define C_AMBER      0xf59e0b
#define C_HERO       0x1e40af

/* a see-through overlay colour for RFILL (alpha = opacity 0..255):
 * RFILL blends it over the opaque fill already there; opaque colours for
 * backgrounds go through FILL/RFILL directly */
#define RGBA(rgb, a) OMNI_SEE((rgb), (a))

/* key codes from os/lib/omni.h */
#define K_ESC       OMNI_KEY_ESC
#define K_BACKSPACE OMNI_KEY_BACKSPACE
#define K_ENTER     OMNI_KEY_ENTER
#define K_SLASH     OMNI_KEY_SLASH
#define K_R         OMNI_KEY_R
#define K_SPACE     OMNI_KEY_SPACE
#define K_KPENTER   OMNI_KEY_KPENTER
#define K_HOME      OMNI_KEY_HOME
#define K_UP        OMNI_KEY_UP
#define K_PGUP      OMNI_KEY_PAGEUP
#define K_LEFT      OMNI_KEY_LEFT
#define K_RIGHT     OMNI_KEY_RIGHT
#define K_END       OMNI_KEY_END
#define K_DOWN      OMNI_KEY_DOWN
#define K_PGDN      OMNI_KEY_PAGEDOWN
#define K_DELETE    OMNI_KEY_DELETE

enum { M_DISCOVER, M_INSTALLED, M_CATEGORY, M_SEARCH };

#define SIDE_CAT_BASE 2
#define SIDE_CATS     6
#define SIDE_COUNT    (SIDE_CAT_BASE + SIDE_CATS)

enum { BTN_CARD, BTN_DETAIL, BTN_HERO };

struct rect { int x, y, w, h; };

enum { CAT_LOADING, CAT_READY, CAT_FAILED };

/* one app in the store's run-time table: the system catalog entries, the
 * entries parsed from the remote catalog.txt and sideloaded .omni files.
 * info points into this entry's own string buffers (see app_bind). */
struct store_app {
    struct omni_app_info info;
    char id[80], name[80], category[32], summary[200];
    char publisher[64], version[32], path[160], url[512];
    int  from_catalog;      /* listed in the remote catalog.json            */
};

struct store {
    struct store_app app[STORE_MAX_APPS];
    int  n_apps;
    unsigned char installed[STORE_MAX_APPS];
    int  cat_state;         /* catalog.txt: CAT_LOADING / READY / FAILED   */
    int  cat_pid;           /* wget child fetching catalog.txt, or -1      */
    int  side;              /* selected sidebar entry                     */
    int  detail;            /* catalog index on the detail page, or -1    */
    int  sel, top;          /* selected item, first visible row           */
    int  search_focus;      /* typing in the search field                 */
    int  blink;             /* caret visible                              */
    int  busy_i;            /* catalog index being installed, or -1       */
    int  busy_progress;     /* 0..100                                     */
    long long busy_t0;      /* monotonic ms when that install started     */
    int  busy_pid;          /* wget / omx child of a store install, or -1 */
    int  busy_stage;        /* store install: 0 = download, 1 = omx       */
    int  h;                 /* window content height                      */
    int  ptr_x, ptr_y, ptr_in;  /* last pointer position over the content */
    char query[64];
    char status[200];
    int  dbg_open;              /* D: show the App Store debug log    */
    int  dbg_scroll;            /* log lines scrolled up from the end  */
};

static struct store g_st;

static void app_bind(struct store_app *e)
{
    struct omni_app_info *a = &e->info;

    a->id = e->id;
    a->name = e->name;
    a->path = e->path;
    a->category = e->category;
    a->summary = e->summary;
    a->arg = NULL;
    a->icon_px = NULL;
    a->publisher = e->publisher;
    a->version = e->version;
}

static int find_app_id(const struct store *s, const char *id)
{
    int i;
    for (i = 0; i < s->n_apps; i++)
        if (strcmp(s->app[i].id, id) == 0)
            return i;
    return -1;
}

static const struct { const char *label; char glyph; } g_side[SIDE_COUNT] = {
    { "Discover", 'A' }, { "Installed", 'a' },
    { "System", 'm' }, { "Internet", 'w' }, { "Developer", 'K' },
    { "Productivity", 'E' }, { "Utilities", 'i' }, { "Games", 'S' },
};
static const char *const g_categories[SIDE_CATS] = {
    "System", "Internet", "Developer", "Productivity", "Utilities", "Games",
};

/* ------------------------------------------------------------------ */
/* catalog helpers                                                    */
/* ------------------------------------------------------------------ */

static const char *app_publisher(const struct omni_app_info *a)
{
    return (a->publisher && a->publisher[0]) ? a->publisher : "OmniOS";
}

static const char *app_version(const struct omni_app_info *a)
{
    return (a->version && a->version[0]) ? a->version : "1.0";
}

/* ---- App Store packages (catalog.h: omni_app_store_pkg) -------------- */

/* "$HOME/Apps/<id>.omni": where an installed store app lives */
static void pkg_path(const struct omni_app_info *a, char *out, size_t n)
{
    char dir[PATH_MAX];
    omni_pkg_user_dir(dir, sizeof(dir));
    snprintf(out, n, "%s/%s.omni", dir, a->id);
}

/* where a download waits for omx install to check it */
static void dl_path(const struct omni_app_info *a, char *out, size_t n)
{
    snprintf(out, n, "%s/%s.omni", STORE_TMP_DIR, a->id);
}

/* where the store gets its packages: OMNI_STORE_URL, else url= in
 * OMNI_STORE_CONF (/etc/omnios-store.conf), else the OmniOS release page */
static const char *store_url(void)
{
    static char url[512];
    const char *env = getenv("OMNI_STORE_URL"), *conf = getenv("OMNI_STORE_CONF");
    FILE *f;
    char line[512];

    if (env && *env) {
        snprintf(url, sizeof(url), "%s", env);
    } else {
        snprintf(url, sizeof(url), "%s", STORE_URL_DEF);
        if (!conf || !*conf)
            conf = STORE_CONF;
        f = fopen(conf, "r");
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                char *p = line, *v;
                size_t l;
                while (*p == ' ' || *p == '\t')
                    p++;
                if (strncmp(p, "url=", 4) != 0)
                    continue;
                v = p + 4;
                l = strcspn(v, "\r\n");
                while (l && (v[l - 1] == ' ' || v[l - 1] == '\t'))
                    l--;
                v[l] = '\0';
                if (*v) {
                    snprintf(url, sizeof(url), "%s", v);
                    break;
                }
            }
            fclose(f);
        }
    }
    {
        size_t l = strlen(url);
        while (l && url[l - 1] == '/')
            url[--l] = '\0';
    }
    return url;
}

/* a store app is in the Apps folder and reads as an .omni app */
static int pkg_present(const struct omni_app_info *a)
{
    char p[PATH_MAX];
    struct omni_pkg_info info;
    pkg_path(a, p, sizeof(p));
    if (omni_pkg_read_info(p, &info) != 0)
        return 0;
    omni_pkg_free(&info);
    return 1;
}

/* whether each app is installed: system apps are always there, package
 * apps are installed when their <id>.omni is in the user's Apps folder */
static void store_sync_installed(struct store *s)
{
    int i;

    for (i = 0; i < s->n_apps; i++) {
        struct store_app *e = &s->app[i];
        if (e->info.system)
            s->installed[i] = 1;
        else
            s->installed[i] = (unsigned char)(pkg_present(&e->info) ? 1 : 0);
    }
}

/* the system apps built into this image */
static void catalog_load_local(struct store *s)
{
    int i;

    s->n_apps = 0;
    for (i = 0; i < omni_catalog_n && s->n_apps < STORE_MAX_APPS; i++) {
        const struct omni_app_info *src = &omni_catalog[i];
        struct store_app *e = &s->app[s->n_apps++];

        memset(e, 0, sizeof(*e));
        snprintf(e->id, sizeof(e->id), "%s", src->id ? src->id : "");
        snprintf(e->name, sizeof(e->name), "%s", src->name ? src->name : e->id);
        snprintf(e->category, sizeof(e->category), "%s",
                 src->category ? src->category : "System");
        snprintf(e->summary, sizeof(e->summary), "%s", src->summary ? src->summary : "");
        snprintf(e->publisher, sizeof(e->publisher), "%s",
                 src->publisher ? src->publisher : "OmniOS Team");
        snprintf(e->version, sizeof(e->version), "%s",
                 src->version ? src->version : "1.0");
        snprintf(e->path, sizeof(e->path), "%s", src->path ? src->path : "");
        e->info.color = src->color;
        e->info.glyph = src->glyph;
        e->info.system = src->system;
        e->info.preinstalled = src->preinstalled;
        e->info.rating = src->rating;
        e->info.ratings = src->ratings;
        e->from_catalog = 0;
        app_bind(e);
    }
}

/* append the .omni packages already in the user's Apps folder that the
 * catalog doesn't know (sideloaded apps): they show up under Installed,
 * and can be opened and removed offline */
static void catalog_scan_local_pkgs(struct store *s)
{
    char dir[PATH_MAX];
    DIR *d;
    struct dirent *de;

    omni_pkg_user_dir(dir, sizeof(dir));
    d = opendir(dir);
    if (!d)
        return;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        char id[80], path[PATH_MAX + 80];
        struct omni_pkg_info info;
        struct store_app *e;
        int idx;

        if (l < 6 || strcmp(de->d_name + l - 5, ".omni") != 0)
            continue;
        if (l - 5 >= sizeof(id))
            continue;
        snprintf(id, sizeof(id), "%.*s", (int)(l - 5), de->d_name);
        if (!id[0])
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        idx = find_app_id(s, id);
        if (idx >= 0) {                         /* already listed: installed */
            if (!s->app[idx].info.system)
                s->installed[idx] = 1;
            continue;
        }
        if (s->n_apps >= STORE_MAX_APPS)
            break;
        if (omni_pkg_read_info(path, &info) != 0)
            continue;
        e = &s->app[s->n_apps];
        memset(e, 0, sizeof(*e));
        snprintf(e->id, sizeof(e->id), "%s", id);
        snprintf(e->name, sizeof(e->name), "%s",
                 info.name[0] ? info.name : id);
        snprintf(e->category, sizeof(e->category), "%s",
                 info.category[0] ? info.category : "OmniOS app");
        snprintf(e->summary, sizeof(e->summary), "%s", info.description);
        snprintf(e->publisher, sizeof(e->publisher), "%s",
                 info.author[0] ? info.author : "OmniOS");
        snprintf(e->version, sizeof(e->version), "%s",
                 info.version[0] ? info.version : "1.0");
        e->info.color = info.rgb ? info.rgb : 0x6366f1;
        e->info.glyph = info.glyph ? info.glyph : (info.name[0] ? info.name[0] : '?');
        e->info.system = 0;
        e->info.preinstalled = 0;
        e->from_catalog = 0;
        app_bind(e);
        s->installed[s->n_apps] = 1;
        s->n_apps++;
        omni_pkg_free(&info);
    }
    closedir(d);
}

static int app_present(const struct omni_app_info *a)
{
    if (omni_app_store_pkg(a))
        return 1;               /* offered by the App Store, not the image */
    return access(a->path, X_OK) == 0;
}

static void size_text(const struct store *s, int i, char *out, size_t n)
{
    const struct omni_app_info *a = &s->app[i].info;
    struct stat sb;
    char p[PATH_MAX];

    if (omni_app_store_pkg(a)) {
        pkg_path(a, p, sizeof(p));
        if (s->installed[i] && stat(p, &sb) == 0)
            snprintf(out, n, "%ld KB", (long)((sb.st_size + 1023) / 1024));
        else
            snprintf(out, n, "Download");
        return;
    }
    if (stat(a->path, &sb) != 0)
        snprintf(out, n, "Not in this image");
    else
        snprintf(out, n, "%ld KB", (long)((sb.st_size + 1023) / 1024));
}

static void rating_text(const struct omni_app_info *a, char *out, size_t n)
{
    int r = a->rating;
    if (r <= 0) {
        snprintf(out, n, "New");
        return;
    }
    if (r > 50)
        r = 50;
    if (a->ratings > 0)
        snprintf(out, n, "%d.%d (%d)", r / 10, r % 10, a->ratings);
    else
        snprintf(out, n, "%d.%d", r / 10, r % 10);
}

static void rating_long(const struct omni_app_info *a, char *out, size_t n)
{
    int r = a->rating;
    if (r <= 0) {
        snprintf(out, n, "Not rated yet");
        return;
    }
    if (r > 50)
        r = 50;
    if (a->ratings > 0)
        snprintf(out, n, "%d.%d out of 5  (%d ratings)", r / 10, r % 10,
                 a->ratings);
    else
        snprintf(out, n, "%d.%d out of 5", r / 10, r % 10);
}

/* case-insensitive substring */
static int ci_contains(const char *hay, const char *needle)
{
    size_t nl = strlen(needle), i;
    if (nl == 0)
        return 1;
    for (; *hay; hay++) {
        for (i = 0; i < nl; i++) {
            unsigned char a = (unsigned char)hay[i];
            unsigned char b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z')
                a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (unsigned char)(b - 'A' + 'a');
            if (a != b)
                break;
        }
        if (i == nl)
            return 1;
    }
    return 0;
}

/* every word in the query must appear in the app's name, id, category,
 * summary or publisher */
static int app_matches(const struct omni_app_info *a, const char *q)
{
    char tok[64];
    const char *p = q, *pub = app_publisher(a);

    while (*p) {
        size_t n = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        while (*p && *p != ' ' && *p != '\t' && n + 1 < sizeof(tok))
            tok[n++] = *p++;
        tok[n] = '\0';
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (!(ci_contains(a->name, tok) || ci_contains(a->id, tok) ||
              ci_contains(a->category, tok) || ci_contains(a->summary, tok) ||
              ci_contains(pub, tok)))
            return 0;
    }
    return 1;
}

static int has_query(const struct store *s)
{
    const char *p = s->query;
    while (*p == ' ' || *p == '\t')
        p++;
    return *p != '\0';
}

static int store_mode(const struct store *s)
{
    if (has_query(s))
        return M_SEARCH;
    if (s->side == 0)
        return M_DISCOVER;
    if (s->side == 1)
        return M_INSTALLED;
    return M_CATEGORY;
}

/* fill ids[] with the catalog indices in the current view; returns the count */
static int list_build(const struct store *s, int *ids)
{
    int mode = store_mode(s), n = 0, i;
    const char *cat = s->side >= SIDE_CAT_BASE ?
                      g_categories[s->side - SIDE_CAT_BASE] : "";

    for (i = 0; i < s->n_apps; i++) {
        const struct omni_app_info *a = &s->app[i].info;
        int keep;
        if (mode == M_INSTALLED)
            keep = s->installed[i] != 0;
        else if (mode == M_CATEGORY)
            keep = strcmp(a->category, cat) == 0;
        else if (mode == M_SEARCH)
            keep = app_matches(a, s->query);
        else
            keep = 1;
        if (keep)
            ids[n++] = i;
    }
    return n;
}

/* the app featured on Discover: a different one each day */
static int featured_index(const struct store *s)
{
    static const char *const ids[] = {
        "code", "browser", "defender", "calendar", "snake", "2048", "clock",
    };
    int n = (int)(sizeof(ids) / sizeof(ids[0]));
    long day = (long)(time(NULL) / 86400);
    int k = (int)(((day % n) + n) % n), i;

    for (i = 0; i < n; i++) {
        int j = find_app_id(s, ids[(k + i) % n]);
        if (j >= 0)
            return j;
    }
    return s->n_apps > 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* geometry                                                           */
/* ------------------------------------------------------------------ */

static struct rect mkrect(int x, int y, int w, int h)
{
    struct rect r;
    r.x = x; r.y = y; r.w = w; r.h = h;
    return r;
}

static int rect_has(const struct rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static int ptr_in(const struct store *s, const struct rect *r)
{
    return s->ptr_in && rect_has(r, s->ptr_x, s->ptr_y);
}

static int grid_total_rows(int n, int cols)
{
    return (n + cols - 1) / cols;
}

static int list_cols(const struct store *s)
{
    return store_mode(s) == M_INSTALLED ? 1 : GRID_COLS;
}

static int grid_top(const struct store *s)
{
    return store_mode(s) == M_DISCOVER ? DISCOVER_GRID_Y : LIST_TOP;
}

static int list_bottom(const struct store *s)
{
    return s->h - FOOT_H - 12;
}

static int visible_rows(const struct store *s)
{
    int mode = store_mode(s), top = grid_top(s), bottom = list_bottom(s);
    int gap = mode == M_INSTALLED ? ROW_GAP : CARD_GAP;
    int step = (mode == M_INSTALLED ? ROW_H : CARD_H) + gap;
    int rows = (bottom - top + gap) / step;
    if (rows < 1)
        rows = 1;
    return rows;
}

/* the on-screen rectangle of item idx in the current list */
static struct rect item_rect(const struct store *s, int idx)
{
    int cols = list_cols(s), row = idx / cols, col = idx % cols;
    int vr = row - s->top;

    if (store_mode(s) == M_INSTALLED)
        return mkrect(INNER_X, grid_top(s) + vr * (ROW_H + ROW_GAP),
                      INNER_W, ROW_H);
    return mkrect(INNER_X + col * (CARD_W + CARD_GAP),
                  grid_top(s) + vr * (CARD_H + CARD_GAP), CARD_W, CARD_H);
}

/* item index under the pointer, or -1 */
static int hit_item(const struct store *s, int n, int x, int y)
{
    int cols = list_cols(s), rows = visible_rows(s), r, c;
    for (r = 0; r < rows; r++) {
        for (c = 0; c < cols; c++) {
            int idx = (s->top + r) * cols + c;
            struct rect ir;
            if (idx >= n)
                break;
            ir = item_rect(s, idx);
            if (rect_has(&ir, x, y))
                return idx;
        }
    }
    return -1;
}

static struct rect search_rect(void)
{
    return mkrect(WIN_W - 24 - 356, 15, 356, 38);
}

static struct rect side_rect(int i)
{
    int y;
    if (i < SIDE_CAT_BASE)
        y = SIDE_START + i * SIDE_STEP;
    else
        y = SIDE_CAT_Y + (i - SIDE_CAT_BASE) * SIDE_STEP;
    return mkrect(10, y, SIDE_W - 20, SIDE_ENTRY_H);
}

static struct rect hero_rect(void)
{
    return mkrect(INNER_X, HERO_Y, HERO_W, HERO_H);
}

static struct rect hero_button_rect(void)
{
    return mkrect(INNER_X + INNER_W - 24 - 126, HERO_Y + 90, 126, 34);
}

static struct rect card_button_rect(const struct rect *card)
{
    return mkrect(card->x + CARD_W - 14 - 80, card->y + 106, 80, 28);
}

/* Open/Remove buttons of an Installed row; returns 1 when Remove exists */
static int row_buttons(const struct store *s, int app, const struct rect *row,
                       struct rect *open_r, struct rect *rem_r)
{
    int bh = 30, by = row->y + (ROW_H - bh) / 2;
    int right = row->x + row->w - 14;
    int has_rem = s->installed[app] && !s->app[app].info.system;

    if (has_rem) {
        *rem_r = mkrect(right - 86, by, 86, bh);
        *open_r = mkrect(right - 86 - 8 - 80, by, 80, bh);
    } else {
        *rem_r = mkrect(right - 86, by, 86, bh);
        *open_r = mkrect(right - 80, by, 80, bh);
    }
    return has_rem;
}

static struct rect back_rect(void)
{
    return mkrect(INNER_X, TOP_H + 16, 92, 32);
}

static struct rect primary_rect(void)
{
    return mkrect(DETAIL_TX, DETAIL_ACTION_Y, 160, 38);
}

static struct rect remove_rect(void)
{
    return mkrect(DETAIL_TX + 160 + 12, DETAIL_ACTION_Y, 116, 38);
}

/* ------------------------------------------------------------------ */
/* selection & scrolling                                              */
/* ------------------------------------------------------------------ */

static void clamp_sel(struct store *s)
{
    int ids[STORE_MAX_APPS];
    int n = list_build(s, ids), cols = list_cols(s), rows = visible_rows(s);
    int row, max_top;

    if (n <= 0) {
        s->sel = 0;
        s->top = 0;
        return;
    }
    if (s->sel < 0)
        s->sel = 0;
    if (s->sel >= n)
        s->sel = n - 1;
    if (s->top < 0)
        s->top = 0;
    row = s->sel / cols;
    max_top = grid_total_rows(n, cols) - rows;
    if (max_top < 0)
        max_top = 0;
    if (row < s->top)
        s->top = row;
    if (row >= s->top + rows)
        s->top = row - rows + 1;
    if (s->top > max_top)
        s->top = max_top;
    if (s->top < 0)
        s->top = 0;
}

static void move_sel(struct store *s, int delta)
{
    int ids[STORE_MAX_APPS], n = list_build(s, ids);
    if (n <= 0)
        return;
    s->sel += delta;
    clamp_sel(s);
}

static void scroll_rows(struct store *s, int delta)
{
    int ids[STORE_MAX_APPS], n = list_build(s, ids);
    int cols = list_cols(s), rows = visible_rows(s);
    int max_top = grid_total_rows(n, cols) - rows;
    int first, last;

    if (max_top < 1)
        return;
    s->top += delta;
    if (s->top > max_top)
        s->top = max_top;
    if (s->top < 0)
        s->top = 0;
    first = s->top * cols;
    last = (s->top + rows) * cols - 1;
    if (last > n - 1)
        last = n - 1;
    if (s->sel < first)
        s->sel = first;
    if (s->sel > last)
        s->sel = last;
}

/* the query was edited: leave any detail page and show the results */
static void query_changed(struct store *s)
{
    s->detail = -1;
    s->sel = 0;
    s->top = 0;
    s->status[0] = '\0';
}

static void switch_side(struct store *s, int side)
{
    s->side = side;
    s->query[0] = '\0';
    s->search_focus = 0;
    s->blink = 1;
    query_changed(s);
}

static void open_detail(struct store *s, int app)
{
    s->detail = app;
    s->search_focus = 0;
    s->blink = 1;
    s->status[0] = '\0';
}

static void close_detail(struct store *s)
{
    int app = s->detail, ids[STORE_MAX_APPS], n, i;
    s->detail = -1;
    s->status[0] = '\0';
    n = list_build(s, ids);
    for (i = 0; i < n; i++) {
        if (ids[i] == app) {
            s->sel = i;
            break;
        }
    }
    clamp_sel(s);
}

/* ------------------------------------------------------------------ */
/* installing, removing, opening                                      */
/* ------------------------------------------------------------------ */

static long long now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

/* mkdir -p */
static void mkdir_p(const char *dir)
{
    char tmp[PATH_MAX], *p;
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

/* fork a detached child that runs path with argv (argv[0] is its name),
 * with stdin/out/err on /dev/null and the default SIGCHLD so programs
 * like omx and wget can wait for their own children; returns its pid or -1 */
static pid_t spawn_detached(const char *path, const char *const argv[])
{
    pid_t pid = fork();
    int fd;

    if (pid != 0)
        return pid;
    setsid();
    signal(SIGCHLD, SIG_DFL);
    fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
    }
    execv(path, (char *const *)argv);
    _exit(127);
}

/* ------------------------------------------------------------------ */
/* logging: every App Store action goes to ~/.omnios-store.log        */
/* ------------------------------------------------------------------ */

/* the log file: the user's home when there is one, /tmp otherwise */
static const char *store_log_path(char *out, size_t n)
{
    const char *home = getenv("HOME");

    if (home && *home && strcmp(home, "/") != 0) {
        snprintf(out, n, "%s/.omnios-store.log", home);
        return out;
    }
    mkdir_p(STORE_TMP_DIR);
    snprintf(out, n, "%s/debug.log", STORE_TMP_DIR);
    return out;
}

/* append one timestamped line; logging must never break the App Store */
static void log_msg(const char *fmt, ...)
{
    char path[512], ts[40], line[700];
    time_t t = time(NULL);
    struct tm tmv;
    FILE *f;
    va_list ap;

    localtime_r(&t, &tmv);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);
    f = fopen(store_log_path(path, sizeof(path)), "a");
    if (!f)
        return;
    snprintf(line, sizeof(line), "%s  ", ts);
    va_start(ap, fmt);
    vsnprintf(line + strlen(line), sizeof(line) - strlen(line), fmt, ap);
    va_end(ap);
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
}

/* ---- remote catalog: <store url>/catalog.json ------------------------ */

/* copy a JSON string field into dst (trimmed); returns 1 if present */
static int json_str_field(const struct json *o, const char *key, char *dst,
                          size_t n)
{
    const struct json *v = json_object(o, key);
    const char *s = json_string(v);

    if (!s)
        return 0;
    snprintf(dst, n, "%s", s);
    return 1;
}

/* parse catalog.json ({"apps":[{id,name,category,author,version,glyph,
 * color,description,icon,url}, ...]}) into s->app: new apps are appended,
 * known package apps get their listing refreshed; returns the number of
 * valid entries. System apps keep their built-in listing. */
static int catalog_parse(struct store *s)
{
    FILE *f = fopen(STORE_CATALOG, "r");
    char buf[8192];
    size_t n = 0, r;
    struct json *root, *apps, *a;
    int valid = 0, i;

    if (!f) {
        log_msg("catalog: cached catalog file is missing");
        return 0;
    }
    while ((r = fread(buf + n, 1, sizeof(buf) - 1 - n, f)) > 0) {
        n += r;
        if (n >= sizeof(buf) - 1)
            break;
    }
    fclose(f);
    buf[n] = '\0';
    root = json_parse(buf, n, NULL, 0);
    if (!root) {
        log_msg("catalog: JSON parse failed (%zu bytes)", n);
        return 0;
    }
    apps = json_object(root, "apps");
    if (!apps || apps->type != JSON_ARRAY) {
        log_msg("catalog: JSON has no apps array (%zu bytes)", n);
        json_free(root);
        return 0;
    }
    for (i = 0; i < json_array_size(apps); i++) {
        a = json_array(apps, i);
        char id[80], name[80], category[32], author[64], version[32];
        char glyph[8], color[16], summary[200], url[512];
        int idx;
        struct store_app *e;

        if (!json_object(a, "id") || !json_object(a, "name"))
            continue;
        id[0] = name[0] = category[0] = author[0] = version[0] = 0;
        glyph[0] = color[0] = summary[0] = url[0] = 0;
        json_str_field(a, "id", id, sizeof(id));
        json_str_field(a, "name", name, sizeof(name));
        json_str_field(a, "category", category, sizeof(category));
        json_str_field(a, "author", author, sizeof(author));
        json_str_field(a, "version", version, sizeof(version));
        json_str_field(a, "glyph", glyph, sizeof(glyph));
        json_str_field(a, "color", color, sizeof(color));
        json_str_field(a, "description", summary, sizeof(summary));
        json_str_field(a, "url", url, sizeof(url));
        if (!id[0] || !name[0]) {
            log_msg("catalog: entry %d has no id/name", i);
            continue;
        }
        if (!url[0])
            log_msg("catalog: %s has no download URL", id);
        if (!glyph[0])
            snprintf(glyph, sizeof(glyph), "%c", name[0]);
        if (!color[0])
            snprintf(color, sizeof(color), "#3b82f6");

        idx = find_app_id(s, id);
        if (idx >= 0) {
            if (s->app[idx].info.system)
                continue;
            e = &s->app[idx];
        } else {
            if (s->n_apps >= STORE_MAX_APPS)
                break;
            e = &s->app[s->n_apps];
            memset(e, 0, sizeof(*e));
        }
        snprintf(e->id, sizeof(e->id), "%s", id);
        snprintf(e->name, sizeof(e->name), "%s", name);
        snprintf(e->category, sizeof(e->category), "%s",
                 category[0] ? category : "Other");
        snprintf(e->publisher, sizeof(e->publisher), "%s",
                 author[0] ? author : "OmniOS");
        snprintf(e->version, sizeof(e->version), "%s",
                 version[0] ? version : "1.0");
        snprintf(e->summary, sizeof(e->summary), "%s", summary);
        snprintf(e->url, sizeof(e->url), "%s", url);
        e->info.color = omni_pkg_color(color);
        if (!e->info.color)
            e->info.color = 0x3b82f6;
        e->info.glyph = glyph[0] ? glyph[0] : (e->name[0] ? e->name[0] : '?');
        e->info.system = 0;
        e->info.preinstalled = 0;
        e->from_catalog = 1;
        app_bind(e);
        if (idx < 0)
            s->n_apps++;
        valid++;
    }
    json_free(root);
    log_msg("catalog: parsed %d valid app entries", valid);
    return valid;
}

/* start fetching catalog.json with wget in the background; 0 if it started */
static int catalog_fetch_start(struct store *s)
{
    char url[640];
    const char *av[8];
    pid_t pid;

    mkdir_p(STORE_TMP_DIR);
    unlink(STORE_CATALOG);
    snprintf(url, sizeof(url), "%s/apps.json", store_url());
    log_msg("catalog: fetch %s", url);
    av[0] = "wget";
    av[1] = "-q";
    av[2] = "-T";
    av[3] = "30";
    av[4] = "-O";
    av[5] = STORE_CATALOG;
    av[6] = url;
    av[7] = NULL;
    pid = spawn_detached("/bin/wget", av);
    if (pid < 0) {
        log_msg("catalog: could not start wget: %s", strerror(errno));
        s->cat_state = CAT_FAILED;
        s->cat_pid = -1;
        return -1;
    }
    s->cat_state = CAT_LOADING;
    s->cat_pid = (int)pid;
    return 0;
}

/* collect the catalog fetch: parse it on success, mark a failure for R to
 * retry; returns 1 when something visible changed */
static int catalog_tick(struct store *s)
{
    int st = 0, ok, n;
    pid_t r;

    if (s->cat_pid <= 0)
        return 0;
    r = waitpid((pid_t)s->cat_pid, &st, WNOHANG);
    if (r == 0)
        return 0;
    if (r < 0 && errno == EINTR)
        return 0;
    s->cat_pid = -1;
    ok = r > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    {
        struct stat sb;
        off_t sz = 0;

        if (stat(STORE_CATALOG, &sb) == 0)
            sz = sb.st_size;
        log_msg("catalog: wget exit=%d size=%lld", ok ? 0 : WEXITSTATUS(st),
                (long long)sz);
        if (!ok && sz == 0) {
            char prev[200];
            FILE *f = fopen(STORE_CATALOG, "r");

            if (f) {
                size_t got = fread(prev, 1, sizeof(prev) - 1, f);

                fclose(f);
                prev[got] = '\0';
                while (got && (prev[got - 1] == '\n' || prev[got - 1] == '\r'))
                    prev[--got] = '\0';
                if (got > 160)
                    prev[157] = '.';
                log_msg("catalog: empty/failed body: %.160s", prev);
            }
        }
    }
    n = ok ? catalog_parse(s) : 0;
    if (n <= 0) {
        char prev[240];
        FILE *f = fopen(STORE_CATALOG, "r");
        size_t got;

        prev[0] = '\0';
        if (f) {
            got = fread(prev, 1, sizeof(prev) - 1, f);
            fclose(f);
            prev[got] = '\0';
            while (got && (prev[got - 1] == '\n' || prev[got - 1] == '\r'))
                prev[--got] = '\0';
        }
        log_msg("catalog: body starts: %.200s", prev);
    }
    if (n > 0) {
        s->cat_state = CAT_READY;
        s->status[0] = '\0';
        log_msg("catalog: %d apps ready", n);
        store_sync_installed(s);
        clamp_sel(s);
    } else {
        s->cat_state = CAT_FAILED;
        snprintf(s->status, sizeof(s->status),
                 "Couldn't load the App Store catalog. Press R to retry, D for the log.");
    }
    unlink(STORE_CATALOG);
    return 1;
}

/* start downloading a store app's package with wget; 0 if it started */
static int store_download_start(struct store *s, int app)
{
    const struct omni_app_info *a = &s->app[app].info;
    const struct store_app *e = &s->app[app];
    char tmp[PATH_MAX], url[768];
    const char *av[8];
    pid_t pid;

    mkdir_p(STORE_TMP_DIR);
    dl_path(a, tmp, sizeof(tmp));
    unlink(tmp);
    if (e->url[0])
        snprintf(url, sizeof(url), "%s", e->url);
    else
        snprintf(url, sizeof(url), "%s/%s.omni", store_url(), a->id);
    log_msg("download: %s -> %s", url, tmp);
    av[0] = "wget";
    av[1] = "-q";
    av[2] = "-T";
    av[3] = "30";
    av[4] = "-O";
    av[5] = tmp;
    av[6] = url;
    av[7] = NULL;
    pid = spawn_detached("/bin/wget", av);
    if (pid < 0) {
        snprintf(s->status, sizeof(s->status),
                 "Couldn't download %s. Check your connection and try again.",
                 a->name);
        return -1;
    }
    s->busy_i = app;
    s->busy_progress = 0;
    s->busy_t0 = now_ms();
    s->busy_pid = (int)pid;
    s->busy_stage = 0;
    s->blink = 1;
    snprintf(s->status, sizeof(s->status), "Installing %s...", a->name);
    return 0;
}

/* hand a downloaded package to omx install (seal check, Defender check,
 * copy into the user's Apps folder); 0 if it started */
static int store_omx_install(struct store *s, int app)
{
    const struct omni_app_info *a = &s->app[app].info;
    char tmp[PATH_MAX];
    const char *av[4];
    pid_t pid;

    dl_path(a, tmp, sizeof(tmp));
    av[0] = "omx";
    av[1] = "install";
    av[2] = tmp;
    av[3] = NULL;
    log_msg("install: omx install %s", tmp);
    pid = spawn_detached("/usr/bin/omx", av);
    if (pid < 0)
        return -1;
    s->busy_pid = (int)pid;
    return 0;
}

/* end the busy state: throw the temporary download away and re-clamp */
static void finish_busy(struct store *s)
{
    if (s->busy_i >= 0 && s->busy_i < s->n_apps) {
        char tmp[PATH_MAX];
        dl_path(&s->app[s->busy_i].info, tmp, sizeof(tmp));
        unlink(tmp);
    }
    s->busy_i = -1;
    s->busy_progress = 0;
    s->busy_pid = -1;
    s->busy_stage = 0;
    s->blink = 1;
    clamp_sel(s);
}

static void spawn_app(struct omni_client_conn *conn, struct store *s, int app)
{
    const struct omni_app_info *a = &s->app[app].info;
    const char *av[4];
    pid_t pid;

    (void)conn;                 /* its fd is close-on-exec (see main) */
    log_msg("open: %s (%s)", a->name, a->path[0] ? a->path : a->id);
    if (!a->system) {           /* an .omni package in the user's Apps folder */
        char p[PATH_MAX];
        pkg_path(a, p, sizeof(p));
        if (!s->installed[app] || !pkg_present(a)) {
            snprintf(s->status, sizeof(s->status), "%s is not installed.", a->name);
            return;
        }
        av[0] = "omx";
        av[1] = p;
        av[2] = NULL;
        pid = spawn_detached("/usr/bin/omx", av);
    } else {
        if (!app_present(a)) {
            snprintf(s->status, sizeof(s->status),
                     "%s is not included in this OmniOS image.", a->name);
            return;
        }
        av[0] = a->path;
        av[1] = a->arg;
        av[2] = NULL;
        pid = spawn_detached(a->path, av);
    }
    if (pid < 0)
        snprintf(s->status, sizeof(s->status), "Couldn't start %s: %s.",
                 a->name, strerror(errno));
    else
        snprintf(s->status, sizeof(s->status), "%s is opening...", a->name);
}

static void open_action(struct omni_client_conn *conn, struct store *s, int app)
{
    spawn_app(conn, s, app);
}

/* the Get / Install / Open action for an app, also used by the buttons */
static void primary_action(struct omni_client_conn *conn, struct store *s,
                           int app)
{
    const struct omni_app_info *a = &s->app[app].info;

    if (s->busy_i >= 0)
        return;
    if (s->installed[app]) {
        open_action(conn, s, app);
        return;
    }
    if (a->system) {
        snprintf(s->status, sizeof(s->status),
                 "%s is part of OmniOS and is always installed.", a->name);
        return;
    }
    /* download from GitHub; install_tick() runs omx install after */
    (void)store_download_start(s, app);
}

/* drop app from the table (a sideloaded package that isn't in the catalog
 * after it is removed) */
static void remove_entry(struct store *s, int app)
{
    int i;

    if (s->detail == app)
        s->detail = -1;
    else if (s->detail > app)
        s->detail--;
    if (s->busy_i == app)
        s->busy_i = -1;
    else if (s->busy_i > app)
        s->busy_i--;
    for (i = app; i + 1 < s->n_apps; i++) {
        s->app[i] = s->app[i + 1];
        s->installed[i] = s->installed[i + 1];
    }
    s->n_apps--;
    for (i = 0; i < s->n_apps; i++)
        app_bind(&s->app[i]);
}

static void remove_action(struct omni_client_conn *s_notused, struct store *s,
                          int app)
{
    (void)s_notused;
    const struct omni_app_info *a = &s->app[app].info;
    char p[PATH_MAX];

    if (a->system) {
        snprintf(s->status, sizeof(s->status),
                 "%s is part of OmniOS and can't be removed.", a->name);
        return;
    }
    if (!s->installed[app]) {
        snprintf(s->status, sizeof(s->status), "%s is not installed.", a->name);
        return;
    }
    pkg_path(a, p, sizeof(p));
    if (unlink(p) != 0 && errno != ENOENT) {
        snprintf(s->status, sizeof(s->status), "Couldn't remove %s: %s",
                 a->name, strerror(errno));
        return;
    }
    {
        char name[80];
        int listed = s->app[app].from_catalog;
        snprintf(name, sizeof(name), "%s", a->name);
        if (listed) {
            s->installed[app] = 0;
            if (s->detail == app && store_mode(s) == M_INSTALLED)
                s->detail = -1;
        } else {
            remove_entry(s, app);
        }
        snprintf(s->status, sizeof(s->status), "%s was uninstalled.", name);
    }
    clamp_sel(s);
}

/* advance the install animation / store download from the clock; returns 1
 * when something visible changed (including the install finishing) */
static int install_tick(struct store *s)
{
    int app = s->busy_i, p, st = 0;
    long long el;
    pid_t r;

    if (app < 0 || app >= s->n_apps)
        return 0;

    /* wget downloads the package, then omx install checks it (seal,
     * OmniOS Defender) and copies it into the Apps folder */
    if (s->busy_pid <= 0) {
        char name[80];
        snprintf(name, sizeof(name), "%s", s->app[app].name);
        finish_busy(s);
        snprintf(s->status, sizeof(s->status),
                 "Couldn't download %s. Check your connection and try again.",
                 name);
        return 1;
    }
    r = waitpid((pid_t)s->busy_pid, &st, WNOHANG);
    if (r == 0) {                               /* still running */
        if (s->busy_stage == 0) {               /* fake progress to 85% */
            el = now_ms() - s->busy_t0;
            p = (int)(el * 85 / STORE_DL_MS);
            if (p < 0)
                p = 0;
            if (p > 85)
                p = 85;
            if (p != s->busy_progress) {
                s->busy_progress = p;
                return 1;
            }
        }
        return 0;
    }
    if (r < 0 && errno == EINTR)
        return 0;
    s->busy_pid = -1;                           /* this child is collected */

    if (s->busy_stage == 0) {                   /* wget finished */
        const struct omni_app_info *a = &s->app[app].info;
        char tmp[PATH_MAX];
        struct stat sb;

        dl_path(a, tmp, sizeof(tmp));
        if (stat(tmp, &sb) == 0)
            log_msg("download: wget exit=%d size=%lld",
                    r > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                    (long long)sb.st_size);
        if (r < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0 ||
            stat(tmp, &sb) != 0 || sb.st_size < 12) {
            finish_busy(s);
            snprintf(s->status, sizeof(s->status),
                     "Couldn't download %s. Check your connection and try again.",
                     a->name);
            return 1;
        }
        if (store_omx_install(s, app) != 0) {
            int e = errno;
            finish_busy(s);
            snprintf(s->status, sizeof(s->status), "Couldn't install %s: %s.",
                     a->name, strerror(e));
            return 1;
        }
        s->busy_stage = 1;
        s->busy_progress = 90;
        return 1;
    }

    /* omx install finished */
    {
        const struct omni_app_info *a = &s->app[app].info;
        char pp[PATH_MAX], name[80];
        int ok = r > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 && pkg_present(a);

        snprintf(name, sizeof(name), "%s", a->name);
        pkg_path(a, pp, sizeof(pp));
        log_msg("install: omx exit=%d installed=%d",
                r > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1, ok);
        if (ok) {
            s->installed[app] = 1;
            finish_busy(s);
            snprintf(s->status, sizeof(s->status),
                     "%s was installed. You'll find it in the Start menu.", name);
        } else {
            unlink(pp);                         /* nothing half-installed stays */
            finish_busy(s);
            snprintf(s->status, sizeof(s->status),
                     "Couldn't install %s: the download didn't pass OmniOS's safety check.",
                     name);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* drawing helpers                                                    */
/* ------------------------------------------------------------------ */

/* top of a single line of TrueType text centred in y..y+h */
static int vtext_y(int y, int h, int size)
{
    return y + (h - size * 6 / 5) / 2;
}

/* a Get / Install / Open / Unavailable button (r is its rectangle) */
static void draw_app_button(struct omni_client_conn *c, struct store *s,
                            int app, const struct rect *r, int kind)
{
    const struct omni_app_info *a = &s->app[app].info;
    int present = app_present(a), installed = s->installed[app] != 0;
    int busy = s->busy_i == app, hot = ptr_in(s, r);
    int radius = kind == BTN_DETAIL ? 10 : r->h / 2;
    int fsize = kind == BTN_CARD ? 12 : 13;
    const char *text;
    uint32_t bg, fg;

    if (busy) {
        char lb[40];
        int p = s->busy_progress, bar_y, tw, fw, ty;
        if (p < 0)
            p = 0;
        if (p > 100)
            p = 100;
        if (kind == BTN_CARD) {
            snprintf(lb, sizeof(lb), "Installing");
            fsize = 10;
            ty = r->y + 5;
            bar_y = r->y + r->h - 8;
            tw = r->w - 24;
        } else {
            snprintf(lb, sizeof(lb), "Installing  %d%%", p);
            ty = r->y + (kind == BTN_DETAIL ? 6 : 5);
            bar_y = r->y + r->h - 11;
            tw = r->w - 32;
        }
        omni_client_rfill(c, r->x, r->y, r->w, r->h, radius, C_BLUE_SOFT);
        omni_client_ftext(c, r->x + 2, ty, r->w - 4, OMNI_ALIGN_CENTER, fsize, 1,
                          C_BLUE_DARK, lb);
        omni_client_rfill(c, r->x + (r->w - tw) / 2, bar_y, tw, 4, 2, C_BLUE_TINT2);
        fw = tw * p / 100;
        if (fw < 4)
            fw = 4;
        if (fw > tw)
            fw = tw;
        if (p > 0)
            omni_client_rfill(c, r->x + (r->w - tw) / 2, bar_y, fw, 4, 2, C_BLUE);
        return;
    }

    if (!present) {
        text = "Unavailable";
        if (kind == BTN_HERO) {
            bg = RGBA(0xffffff, 45);
            fg = 0xdbeafe;
        } else {
            bg = C_DISABLED;
            fg = C_DISABLED_TX;
            if (kind == BTN_CARD)
                fsize = 10;
        }
    } else if (installed) {
        text = "Open";
        if (kind == BTN_CARD) {
            bg = hot ? C_BLUE_TINT2 : C_BLUE_TINT;
            fg = C_BLUE_DARK;
        } else if (kind == BTN_HERO) {
            bg = hot ? 0xe0ecff : 0xffffff;
            fg = C_BLUE_DARK;
        } else {
            bg = hot ? C_BLUE_DARK : C_BLUE;
            fg = 0xffffff;
        }
    } else {
        text = kind == BTN_DETAIL ? "Install" : "Get";
        if (kind == BTN_HERO) {
            bg = hot ? 0xe0ecff : 0xffffff;
            fg = C_BLUE_DARK;
        } else {
            bg = hot ? C_BLUE_DARK : C_BLUE;
            fg = 0xffffff;
        }
    }
    omni_client_rfill(c, r->x, r->y, r->w, r->h, radius, bg);
    omni_client_ftext(c, r->x + 2, vtext_y(r->y, r->h, fsize), r->w - 4,
                      OMNI_ALIGN_CENTER, fsize, 1, fg, text);
}

/* a card in Discover / a category / search results */
static void draw_card(struct omni_client_conn *c, struct store *s, int app,
                      int idx, const struct rect *r)
{
    const struct omni_app_info *a = &s->app[app].info;
    int selected = idx == s->sel, hovered = ptr_in(s, r);
    int installed = s->installed[app] != 0;
    uint32_t outer = selected ? C_BLUE : hovered ? C_BLUE_TINT2 : C_BORDER;
    int inset = selected ? 2 : 1;
    struct rect br = card_button_rect(r);
    char rt[64];

    omni_client_rfill(c, r->x, r->y, r->w, r->h, 14, outer);
    omni_client_rfill(c, r->x + inset, r->y + inset, r->w - 2 * inset,
                      r->h - 2 * inset, 14 - inset,
                      hovered && !selected ? C_HOVER_FILL : C_CARD);

    omni_client_icon(c, r->x + 16, r->y + 12, 44, a->color, a->glyph);
    if (installed) {                    /* a small green "installed" dot */
        omni_client_rfill(c, r->x + 46, r->y + 42, 16, 16, 8, 0xffffff);
        omni_client_rfill(c, r->x + 48, r->y + 44, 12, 12, 6, C_GREEN);
    }

    omni_client_ftext(c, r->x + 70, r->y + 12, r->w - 70 - 14, OMNI_ALIGN_LEFT,
                      14, 1, C_INK, a->name);
    omni_client_ftext(c, r->x + 70, r->y + 31, r->w - 70 - 14, OMNI_ALIGN_LEFT,
                      10, 0, C_DIM, a->category);
    rating_text(a, rt, sizeof(rt));
    if (a->rating > 0)
        omni_client_rfill(c, r->x + 71, r->y + 50, 8, 8, 4, C_AMBER);
    omni_client_ftext(c, r->x + (a->rating > 0 ? 84 : 70), r->y + 45,
                      r->w - 70 - 14, OMNI_ALIGN_LEFT, 10, 0, C_DIM, rt);

    omni_client_ftext(c, r->x + 16, r->y + 67, r->w - 32, OMNI_ALIGN_LEFT, 12,
                      0, C_TEXT, a->summary);
    omni_client_ftext(c, r->x + 16, r->y + 115, 110, OMNI_ALIGN_LEFT, 10, 0,
                      C_MUTE, app_publisher(a));
    draw_app_button(c, s, app, &br, BTN_CARD);
}

/* a row in the Installed list */
static void draw_row(struct omni_client_conn *c, struct store *s, int app,
                     int idx, const struct rect *r)
{
    const struct omni_app_info *a = &s->app[app].info;
    int selected = idx == s->sel, hovered = ptr_in(s, r);
    uint32_t outer = selected ? C_BLUE : hovered ? C_BLUE_TINT2 : C_BORDER;
    int inset = selected ? 2 : 1;
    int present = app_present(a);
    struct rect open_r, rem_r;
    int has_rem = row_buttons(s, app, r, &open_r, &rem_r);
    int tx = r->x + 68, tw = open_r.x - 10 - tx;
    char meta[160];

    if (tw < 60)
        tw = 60;
    omni_client_rfill(c, r->x, r->y, r->w, r->h, 12, outer);
    omni_client_rfill(c, r->x + inset, r->y + inset, r->w - 2 * inset,
                      r->h - 2 * inset, 12 - inset,
                      hovered && !selected ? C_HOVER_FILL : C_CARD);

    omni_client_icon(c, r->x + 14, r->y + 12, 40, a->color, a->glyph);
    omni_client_ftext(c, tx, r->y + 6, tw, OMNI_ALIGN_LEFT, 13, 1, C_INK,
                      a->name);
    snprintf(meta, sizeof(meta), "%.40s  -  %.60s", a->category,
             app_publisher(a));
    omni_client_ftext(c, tx, r->y + 24, tw, OMNI_ALIGN_LEFT, 10, 0, C_DIM,
                      meta);
    omni_client_ftext(c, tx, r->y + 38, tw, OMNI_ALIGN_LEFT, 11, 0, C_TEXT,
                      a->summary);

    /* Open */
    {
        int hot = ptr_in(s, &open_r);
        int fs = 12;
        uint32_t bg = hot ? C_BLUE_TINT2 : C_BLUE_TINT;
        uint32_t fg = C_BLUE_DARK;
        const char *lb = "Open";
        if (!present) {
            fs = 10;
            bg = C_DISABLED;
            fg = C_DISABLED_TX;
            lb = "Unavailable";
        }
        omni_client_rfill(c, open_r.x, open_r.y, open_r.w, open_r.h, 15, bg);
        omni_client_ftext(c, open_r.x + 2, vtext_y(open_r.y, open_r.h, fs),
                          open_r.w - 4, OMNI_ALIGN_CENTER, fs, 1, fg, lb);
    }
    (void)has_rem;
    if (has_rem) {                      /* Remove */
        int hot = ptr_in(s, &rem_r);
        omni_client_rfill(c, rem_r.x, rem_r.y, rem_r.w, rem_r.h, 15,
                          hot ? 0xfca5a5 : C_DANGER_BD);
        omni_client_rfill(c, rem_r.x + 1, rem_r.y + 1, rem_r.w - 2,
                          rem_r.h - 2, 14, hot ? C_DANGER_BG : C_CARD);
        omni_client_ftext(c, rem_r.x + 2, vtext_y(rem_r.y, rem_r.h, 12),
                          rem_r.w - 4, OMNI_ALIGN_CENTER, 12, 1, C_DANGER,
                          "Remove");
    }
}

/* the scrollbar beside a list; drawn only when the list scrolls */
static void draw_scrollbar(struct omni_client_conn *c, struct store *s, int n,
                           int rows)
{
    int cols = list_cols(s), total = grid_total_rows(n, cols);
    int y0 = grid_top(s), y1 = list_bottom(s), h = y1 - y0;
    int th, ty, hot;
    struct rect track;

    if (total <= rows || h <= 0)
        return;
    th = h * rows / total;
    if (th < 30)
        th = 30;
    ty = y0 + (h - th) * s->top / (total - rows);
    track = mkrect(SCROLL_X, y0, SCROLL_W, h);
    hot = ptr_in(s, &track);
    omni_client_rfill(c, SCROLL_X, y0, SCROLL_W, h, 3, 0xe8edf5);
    omni_client_rfill(c, SCROLL_X, ty, SCROLL_W, th, 3,
                      hot ? 0x94a3b8 : 0xc4cedc);
}

/* a click on the scrollbar track; returns 1 when the click was consumed */
static int scrollbar_click(struct store *s, int n, int x, int y)
{
    int cols = list_cols(s), rows = visible_rows(s);
    int total = grid_total_rows(n, cols);
    int y0 = grid_top(s), y1 = list_bottom(s), h = y1 - y0;
    int th, ty;

    if (total <= rows || h <= 0)
        return 0;
    if (x < SCROLL_X - 8 || x >= SCROLL_X + SCROLL_W + 8 || y < y0 || y >= y1)
        return 0;
    th = h * rows / total;
    if (th < 30)
        th = 30;
    ty = y0 + (h - th) * s->top / (total - rows);
    if (y < ty)
        scroll_rows(s, -rows);
    else if (y >= ty + th)
        scroll_rows(s, rows);
    return 1;
}

static void draw_grid(struct omni_client_conn *c, struct store *s, const int *ids,
                      int n, int rows, int cols)
{
    int r, col;
    for (r = 0; r < rows; r++) {
        for (col = 0; col < cols; col++) {
            int idx = (s->top + r) * cols + col;
            struct rect ir;
            if (idx >= n)
                break;
            ir = item_rect(s, idx);
            draw_card(c, s, ids[idx], idx, &ir);
        }
    }
    draw_scrollbar(c, s, n, rows);
}

static void draw_heading(struct omni_client_conn *c, const char *title,
                         const char *meta)
{
    omni_client_ftext(c, INNER_X, TOP_H + 17, INNER_W - 200, OMNI_ALIGN_LEFT,
                      19, 1, C_INK, title);
    if (meta && meta[0])
        omni_client_ftext(c, INNER_X + INNER_W - 190, TOP_H + 24, 190,
                          OMNI_ALIGN_RIGHT, 11, 0, C_DIM, meta);
}

static void draw_empty(struct omni_client_conn *c, struct store *s,
                       const char *title, const char *sub)
{
    int cx = INNER_X + INNER_W / 2, top = grid_top(s) + 54;

    omni_client_rfill(c, cx - 36, top, 72, 72, 20, C_BLUE_SOFT);
    omni_client_icon(c, cx - 24, top + 12, 48, C_BLUE, 'A');
    omni_client_ftext(c, INNER_X + 60, top + 96, INNER_W - 120,
                      OMNI_ALIGN_CENTER, 18, 1, C_INK, title);
    if (sub && sub[0])
        omni_client_ftext(c, INNER_X + 60, top + 124, INNER_W - 120,
                          OMNI_ALIGN_CENTER, 12, 0, C_DIM, sub);
}

static void draw_discover(struct omni_client_conn *c, struct store *s,
                          const int *ids, int n, int rows, int cols)
{
    int fa = featured_index(s);
    const struct omni_app_info *a = fa >= 0 ? &s->app[fa].info : NULL;
    struct rect hr = hero_rect(), hb = hero_button_rect();
    int hot = ptr_in(s, &hr), installed_n = 0, i;
    char meta[200], rt[64];

    if (!a) {
        draw_empty(c, s, "Loading the App Store catalog",
                   "Apps published for OmniOS will appear here in a moment.");
        return;
    }
    omni_client_rfill(c, hr.x, hr.y, hr.w, hr.h, 16, C_HERO);
    /* soft decorative glows, kept inside the rounded corners */
    omni_client_rfill(c, hr.x + hr.w - 210, hr.y + 20, 160, 100, 50,
                      RGBA(0x60a5fa, 45));
    omni_client_rfill(c, hr.x + hr.w - 90, hr.y + 62, 60, 56, 28,
                      RGBA(0x93c5fd, 35));
    if (hot && !ptr_in(s, &hb))
        omni_client_rfill(c, hr.x, hr.y, hr.w, hr.h, 16, RGBA(0xffffff, 14));

    omni_client_ftext(c, hr.x + 24, hr.y + 15, 300, OMNI_ALIGN_LEFT, 10, 1,
                      0xbfdbfe, "FEATURED");
    omni_client_ftext(c, hr.x + 24, hr.y + 32, HERO_TW, OMNI_ALIGN_LEFT, 24, 1,
                      0xffffff, a->name);
    omni_client_ftext(c, hr.x + 24, hr.y + 70, HERO_TW, OMNI_ALIGN_LEFT, 13, 0,
                      0xdbeafe, a->summary);
    rating_text(a, rt, sizeof(rt));
    if (a->rating > 0)
        snprintf(meta, sizeof(meta), "%.40s  -  %.50s  -  %s rating",
                 a->category, app_publisher(a), rt);
    else
        snprintf(meta, sizeof(meta), "%.40s  -  %.50s  -  New", a->category,
                 app_publisher(a));
    omni_client_ftext(c, hr.x + 24, hr.y + 97, HERO_TW, OMNI_ALIGN_LEFT, 11, 0,
                      0xc7d7fb, meta);
    omni_client_icon(c, hr.x + hr.w - 24 - 64, hr.y + 16, 64, a->color,
                     a->glyph);
    draw_app_button(c, s, fa, &hb, BTN_HERO);

    for (i = 0; i < n; i++)
        installed_n += s->installed[ids[i]] ? 1 : 0;
    omni_client_ftext(c, INNER_X, HERO_Y + HERO_H + 15, 300, OMNI_ALIGN_LEFT,
                      15, 1, C_INK, "All apps");
    snprintf(meta, sizeof(meta), "%d apps  -  %d installed", n, installed_n);
    omni_client_ftext(c, INNER_X + INNER_W - 260, HERO_Y + HERO_H + 19, 260,
                      OMNI_ALIGN_RIGHT, 11, 0, C_DIM, meta);
    draw_grid(c, s, ids, n, rows, cols);
}

static void draw_detail(struct omni_client_conn *c, struct store *s, int app)
{
    const struct omni_app_info *a = &s->app[app].info;
    int present = app_present(a), installed = s->installed[app] != 0;
    struct rect back = back_rect(), pr = primary_rect(), rr = remove_rect();
    int bhot = ptr_in(s, &back), show_remove = installed && !a->system;
    char buf[320], pubver[256], size[48], rt[96];
    int line_y, card_y = DETAIL_CARD_Y;
    int avail = list_bottom(s) - card_y, max_rows, i;

    /* Back button */
    omni_client_rfill(c, back.x, back.y, back.w, back.h, 8,
                      bhot ? C_BLUE_TINT2 : C_BORDER);
    omni_client_rfill(c, back.x + 1, back.y + 1, back.w - 2, back.h - 2, 7,
                      bhot ? C_BLUE_SOFT : C_CARD);
    omni_client_ftext(c, back.x, vtext_y(back.y, back.h, 12), back.w,
                      OMNI_ALIGN_CENTER, 12, 1,
                      bhot ? C_BLUE_DARK : C_TEXT, "< Back");

    /* icon, name, publisher and version */
    omni_client_icon(c, INNER_X, DETAIL_TOP, 96, a->color, a->glyph);
    omni_client_ftext(c, DETAIL_TX, DETAIL_TOP, DETAIL_TW, OMNI_ALIGN_LEFT,
                      26, 1, C_INK, a->name);
    snprintf(pubver, sizeof(pubver), "%.60s  -  Version %.32s",
             app_publisher(a), app_version(a));
    omni_client_ftext(c, DETAIL_TX, DETAIL_TOP + 42, DETAIL_TW, OMNI_ALIGN_LEFT,
                      12, 0, C_DIM, pubver);

    size_text(s, app, size, sizeof(size));
    line_y = DETAIL_TOP + 65;
    if (a->rating > 0) {
        omni_client_rfill(c, DETAIL_TX + 1, line_y + 4, 9, 9, 4, C_AMBER);
        rating_long(a, rt, sizeof(rt));
        snprintf(buf, sizeof(buf), "%s  -  %.40s  -  %s", rt, a->category,
                 size);
        omni_client_ftext(c, DETAIL_TX + 17, line_y, DETAIL_TW - 17,
                          OMNI_ALIGN_LEFT, 12, 0, C_TEXT, buf);
    } else {
        snprintf(buf, sizeof(buf), "New  -  %.40s  -  %s", a->category, size);
        omni_client_ftext(c, DETAIL_TX, line_y, DETAIL_TW, OMNI_ALIGN_LEFT, 12,
                          0, C_TEXT, buf);
    }

    /* actions */
    draw_app_button(c, s, app, &pr, BTN_DETAIL);
    if (show_remove) {
        int rhot = ptr_in(s, &rr);
        omni_client_rfill(c, rr.x, rr.y, rr.w, rr.h, 10,
                          rhot ? 0xfca5a5 : C_DANGER_BD);
        omni_client_rfill(c, rr.x + 1, rr.y + 1, rr.w - 2, rr.h - 2, 9,
                          rhot ? C_DANGER_BG : C_CARD);
        omni_client_ftext(c, rr.x, vtext_y(rr.y, rr.h, 13), rr.w,
                          OMNI_ALIGN_CENTER, 13, 1, C_DANGER, "Remove");
    }

    omni_client_fill(c, INNER_X, DETAIL_DIV_Y, INNER_W, 1, C_BORDER);

    /* About this app */
    omni_client_ftext(c, INNER_X, DETAIL_ABOUT_Y, INNER_W, OMNI_ALIGN_LEFT,
                      15, 1, C_INK, "About this app");
    omni_client_ftext(c, INNER_X, DETAIL_ABOUT_Y + 27, INNER_W, OMNI_ALIGN_LEFT,
                      13, 0, C_TEXT, a->summary);

    /* details card: as many rows as fit above the footer */
    if (avail < 44)
        return;
    max_rows = (avail - 16) / 28;
    if (max_rows > 6)
        max_rows = 6;
    if (max_rows < 1)
        max_rows = 1;
    {
        int card_h = 16 + max_rows * 28;
        omni_client_rfill(c, INNER_X, card_y, INNER_W, card_h, 12, C_BORDER);
        omni_client_rfill(c, INNER_X + 1, card_y + 1, INNER_W - 2, card_h - 2,
                          11, C_CARD);
        for (i = 0; i < max_rows; i++) {
            int ry = card_y + 8 + i * 28;
            char val[192];
            const char *lab = "", *src = val;
            switch (i) {
            case 0:
                lab = "Category";
                snprintf(val, sizeof(val), "%.80s", a->category);
                break;
            case 1:
                lab = "Publisher";
                snprintf(val, sizeof(val), "%.80s", app_publisher(a));
                break;
            case 2:
                lab = "Version";
                snprintf(val, sizeof(val), "%.80s", app_version(a));
                break;
            case 3:
                lab = "Size";
                snprintf(val, sizeof(val), "%s", size);
                break;
            case 4:
                lab = "Rating";
                rating_long(a, val, sizeof(val));
                break;
            default:
                lab = "Status";
                if (a->system)
                    snprintf(val, sizeof(val), "Built in to OmniOS");
                else
                    snprintf(val, sizeof(val), "%s",
                             installed ? "Installed" : "Available to install");
                (void)present;
                break;
            }
            omni_client_ftext(c, INNER_X + 20, ry + 7, 110, OMNI_ALIGN_LEFT,
                              11, 0, C_DIM, lab);
            omni_client_ftext(c, INNER_X + 140, ry + 6, INNER_W - 160,
                              OMNI_ALIGN_LEFT, 12, 0, C_INK, src);
            if (i + 1 < max_rows)
                omni_client_fill(c, INNER_X + 20, ry + 27, INNER_W - 40, 1,
                                 0xeef2f7);
        }
    }
}

static void draw_sidebar(struct omni_client_conn *c, struct store *s)
{
    int i;

    omni_client_fill(c, 0, TOP_H, SIDE_W, s->h - TOP_H, C_SIDE_BG);
    omni_client_fill(c, SIDE_W - 1, TOP_H, 1, s->h - TOP_H, C_SIDE_LINE);
    for (i = 0; i < SIDE_COUNT; i++) {
        struct rect r = side_rect(i);
        int active = i == s->side, hot = ptr_in(s, &r);

        if (active) {
            omni_client_rfill(c, r.x, r.y, r.w, r.h, 10, C_CARD);
            omni_client_rfill(c, r.x + 4, r.y + 9, 3, r.h - 18, 2, C_BLUE);
        } else if (hot) {
            omni_client_rfill(c, r.x, r.y, r.w, r.h, 10, RGBA(0xffffff, 130));
        }
        omni_client_icon(c, r.x + 14, r.y + 9, 18, 0, g_side[i].glyph);
        omni_client_ftext(c, r.x + 42, vtext_y(r.y, r.h, 13), r.w - 42 - 8,
                          OMNI_ALIGN_LEFT, 13, active ? 1 : 0,
                          active ? C_INK : 0x334155, g_side[i].label);
    }
    omni_client_ftext(c, 24, SIDE_LABEL_Y, SIDE_W - 48, OMNI_ALIGN_LEFT, 10, 1,
                      C_MUTE, "Categories");
}

static void draw_topbar(struct omni_client_conn *c, struct store *s)
{
    struct rect sr = search_rect();
    int hot = ptr_in(s, &sr);
    char disp[80];

    omni_client_grad(c, 0, 0, WIN_W, TOP_H, C_TOP_A, C_TOP_B, 0);
    /* brand tile + app icon */
    omni_client_rfill(c, 20, 13, 42, 42, 11, 0xffffff);
    omni_client_icon(c, 24, 17, 34, C_BLUE, 'A');
    omni_client_ftext(c, 74, 12, 360, OMNI_ALIGN_LEFT, 21, 1, 0xffffff,
                      "App Store");
    omni_client_ftext(c, 74, 39, 380, OMNI_ALIGN_LEFT, 11, 0, C_TOPBAR_DIM,
                      "Apps and games for your OmniOS PC");

    /* search field */
    if (s->search_focus) {
        omni_client_rfill(c, sr.x - 2, sr.y - 2, sr.w + 4, sr.h + 4, 21,
                          RGBA(0xffffff, 120));
        omni_client_rfill(c, sr.x, sr.y, sr.w, sr.h, 19,
                          RGBA(0x0b2559, 190));
    } else {
        omni_client_rfill(c, sr.x, sr.y, sr.w, sr.h, 19,
                          RGBA(0x0b2559, hot ? 95 : 128));
    }
    omni_client_icon(c, sr.x + 13, sr.y + 11, 16, 0, 's');
    if (s->search_focus) {
        snprintf(disp, sizeof(disp), "%s%s", s->query, s->blink ? "|" : "");
        if (disp[0])
            omni_client_ftext(c, sr.x + 37, vtext_y(sr.y, sr.h, 14), sr.w - 49,
                              OMNI_ALIGN_LEFT, 14, 0, 0xffffff, disp);
    } else if (s->query[0]) {
        omni_client_ftext(c, sr.x + 37, vtext_y(sr.y, sr.h, 14), sr.w - 49,
                          OMNI_ALIGN_LEFT, 14, 0, 0xffffff, s->query);
    } else {
        omni_client_ftext(c, sr.x + 37, vtext_y(sr.y, sr.h, 14), sr.w - 49,
                          OMNI_ALIGN_LEFT, 14, 0, 0xafc7f7,
                          "Search apps and categories");
    }
}

static void draw_footer(struct omni_client_conn *c, struct store *s)
{
    int y = s->h - FOOT_H, strong = 0;
    char line[200];
    const char *text;

    omni_client_fill(c, SIDE_W, y, WIN_W - SIDE_W, FOOT_H, C_FOOT_BG);
    omni_client_fill(c, SIDE_W, y, WIN_W - SIDE_W, 1, C_FOOT_LINE);

    if (s->busy_i >= 0) {
        snprintf(line, sizeof(line), "Installing %s...  %d%%",
                 s->app[s->busy_i].name, s->busy_progress);
        text = line;
        strong = 1;
    } else if (s->status[0]) {
        text = s->status;
        strong = 1;
    } else if (s->cat_state == CAT_LOADING) {
        text = "Loading the App Store catalog...";
    } else if (s->cat_state == CAT_FAILED) {
        text = "Couldn't load the App Store catalog. R retries, D opens the log.";
        strong = 1;
    } else if (s->detail >= 0) {
        text = "Esc goes back  -  Enter installs or opens  -  Delete removes  -  click Back";
    } else if (s->search_focus) {
        text = "Type to search  -  Enter shows the results  -  Esc clears or leaves the search";
    } else if (has_query(s)) {
        text = "Esc clears the search  -  / or Ctrl+F edits it  -  Enter opens  -  Space gets or removes";
    } else {
        text = "Click an app for details  -  Enter opens  -  Space gets or removes  -  Delete removes  -  / searches";
    }
    omni_client_ftext(c, SIDE_W + PAD, vtext_y(y, FOOT_H, 11),
                      WIN_W - SIDE_W - 2 * PAD, OMNI_ALIGN_LEFT, 11, 0,
                      strong ? C_TEXT : C_DIM, text);
}

/* ------------------------------------------------------------------ */
/* debug log viewer (press D)                                          */
/* ------------------------------------------------------------------ */

#define DEBUG_MAX_LINES 400
#define DEBUG_LINE_MAX 220
#define DEBUG_RAW_MAX (256 * 1024)

static struct {
    char lines[DEBUG_MAX_LINES][DEBUG_LINE_MAX];
    int total;
    int shown;
} g_dbg;

/* read the log, keeping the last DEBUG_MAX_LINES lines */
static void debug_refresh(void)
{
    char path[512], raw[DEBUG_RAW_MAX];
    size_t n = 0, r;
    FILE *f;
    char *p, *nl;
    int total = 0, shown, first, i, len;

    f = fopen(store_log_path(path, sizeof(path)), "r");
    if (!f) {
        g_dbg.total = g_dbg.shown = 0;
        return;
    }
    while (n < sizeof(raw) - 1 && (r = fread(raw + n, 1, sizeof(raw) - 1 - n, f)) > 0)
        n += r;
    fclose(f);
    raw[n] = '\0';

    for (p = raw; (nl = strchr(p, '\n')) != NULL; p = nl + 1)
        total++;
    if (n > 0 && raw[n - 1] != '\n')
        total++;
    if (total == 0) {
        g_dbg.total = g_dbg.shown = 0;
        return;
    }

    g_dbg.total = total;
    shown = total < DEBUG_MAX_LINES ? total : DEBUG_MAX_LINES;
    g_dbg.shown = shown;
    first = total - shown;
    i = 0;
    p = raw;
    for (;;) {
        nl = strchr(p, '\n');
        len = nl ? (int)(nl - p) : (int)strlen(p);
        if (i >= first) {
            if (len >= DEBUG_LINE_MAX)
                len = DEBUG_LINE_MAX - 1;
            memcpy(g_dbg.lines[i - first], p, (size_t)len);
            g_dbg.lines[i - first][len] = '\0';
        }
        i++;
        if (!nl)
            break;
        p = nl + 1;
        if (*p == '\0')
            break;
    }
}

static void draw_debug(struct omni_client_conn *c, struct store *s)
{
    char path[512], shown_path[512];
    int x = 32, y = 96, w = WIN_W - 64, h = s->h - 160;
    int rows, i, first, maxscroll;

    debug_refresh();
    store_log_path(path, sizeof(path));
    snprintf(shown_path, sizeof(shown_path), "%s", path);

    omni_client_fill(c, 0, 0, WIN_W, s->h, 0xeef2f8);
    omni_client_rfill(c, 24, 16, WIN_W - 48, 62, 12, 0x1e293b);
    omni_client_ftext(c, 46, 26, 600, OMNI_ALIGN_LEFT, 22, 1, 0xffffff, "Debug log");
    omni_client_ftext(c, 46, 56, 760, OMNI_ALIGN_LEFT, 11, 0, 0xbfc7d8,
                      "Every App Store action is appended to this log.");
    omni_client_ftext(c, WIN_W - 24 - 520, 32, 500, OMNI_ALIGN_RIGHT, 11, 0,
                      0xbfc7d8, shown_path);

    omni_client_rfill(c, x, y, w, h, 10, 0xffffff);
    omni_client_fill(c, x, y, w, 1, 0xe2e8f0);

    rows = (h - 76) / 18;
    if (rows > DEBUG_MAX_LINES)
        rows = DEBUG_MAX_LINES;
    if (rows < 1)
        rows = 1;
    maxscroll = g_dbg.shown > rows ? g_dbg.shown - rows : 0;
    if (s->dbg_scroll > maxscroll)
        s->dbg_scroll = maxscroll;
    if (s->dbg_scroll < 0)
        s->dbg_scroll = 0;
    first = g_dbg.shown - s->dbg_scroll - rows;
    if (first < 0)
        first = 0;

    if (g_dbg.shown == 0)
        omni_client_ftext(c, x + 20, y + 24, w - 120, OMNI_ALIGN_LEFT, 13, 0,
                          0x64748b,
                          "The log is empty. Open the App Store and try again.");
    else
        for (i = 0; i < rows && first + i < g_dbg.shown; i++)
            omni_client_ftext(c, x + 20, y + 18 + i * 18, w - 120,
                              OMNI_ALIGN_LEFT, 11, 0, 0x0f172a,
                              g_dbg.lines[first + i]);

    if (g_dbg.shown > rows) {
        int track_y = y + 18, track_h = (rows - 1) * 18 + 18, th, ty;

        th = track_h * rows / g_dbg.shown;
        if (th < 24)
            th = 24;
        ty = track_y + (track_h - th) * s->dbg_scroll / maxscroll;
        omni_client_rfill(c, x + w - 16, track_y, 6, track_h, 3, 0xe8edf5);
        omni_client_rfill(c, x + w - 16, ty, 6, th, 3, 0x94a3b8);
    }
    omni_client_ftext(c, x + 20, y + h - 34, w - 40, OMNI_ALIGN_LEFT, 11, 0,
                      0x64748b,
                      "Wheel or Up/Down and PgUp/PgDn scroll  -  Esc closes");
}

static void store_draw(struct omni_client_conn *c, struct store *s)
{
    int ids[STORE_MAX_APPS], n, mode, rows, cols;
    char title[160], meta[64];

    if (s->dbg_open) {
        draw_debug(c, s);
        return;
    }

    if (s->detail >= s->n_apps)
        s->detail = -1;
    if (s->side < 0 || s->side >= SIDE_COUNT)
        s->side = 0;
    clamp_sel(s);

    omni_client_fill(c, 0, 0, WIN_W, s->h, C_BG);
    draw_topbar(c, s);
    draw_sidebar(c, s);
    omni_client_fill(c, SIDE_W, TOP_H, WIN_W - SIDE_W,
                     s->h - TOP_H - FOOT_H, C_BG);

    mode = store_mode(s);
    n = list_build(s, ids);
    rows = visible_rows(s);
    cols = list_cols(s);

    if (s->detail >= 0) {
        draw_detail(c, s, s->detail);
    } else if (mode == M_DISCOVER) {
        draw_discover(c, s, ids, n, rows, cols);
    } else {
        switch (mode) {
        case M_INSTALLED:
            snprintf(title, sizeof(title), "Installed apps");
            snprintf(meta, sizeof(meta), "%d %s", n, n == 1 ? "app" : "apps");
            break;
        case M_SEARCH:
            snprintf(title, sizeof(title), "Search: %.100s", s->query);
            snprintf(meta, sizeof(meta), "%d %s", n,
                     n == 1 ? "result" : "results");
            break;
        default: {
            const char *cat = g_categories[s->side - SIDE_CAT_BASE];
            snprintf(title, sizeof(title), "%s", cat);
            snprintf(meta, sizeof(meta), "%d %s", n, n == 1 ? "app" : "apps");
            break;
        }
        }
        draw_heading(c, title, meta);
        if (n == 0) {
            if (mode == M_SEARCH) {
                char sub[160];
                snprintf(sub, sizeof(sub),
                         "Nothing matches \"%.40s\". Try a name like Snake or a category like Games.",
                         s->query);
                draw_empty(c, s, "No results", sub);
            } else if (mode == M_INSTALLED) {
                draw_empty(c, s, "No apps installed",
                           "Apps you get from the App Store show up here.");
            } else {
                draw_empty(c, s, "Nothing here yet",
                           "There are no apps in this category.");
            }
        } else if (mode == M_INSTALLED) {
            int r, total = grid_total_rows(n, cols);
            for (r = 0; r < rows && s->top + r < total; r++) {
                int idx = (s->top + r) * cols;
                struct rect ir;
                if (idx >= n)
                    break;
                ir = item_rect(s, idx);
                draw_row(c, s, ids[idx], idx, &ir);
            }
            draw_scrollbar(c, s, n, rows);
        } else {
            draw_grid(c, s, ids, n, rows, cols);
        }
    }
    draw_footer(c, s);
}

/* ------------------------------------------------------------------ */
/* input                                                              */
/* ------------------------------------------------------------------ */

static void on_click(struct omni_client_conn *conn, struct store *s, int x,
                     int y)
{
    struct rect sr = search_rect();
    int i;

    if (rect_has(&sr, x, y)) {              /* the search box */
        s->search_focus = 1;
        s->blink = 1;
        s->detail = -1;
        return;
    }
    s->search_focus = 0;
    s->blink = 1;

    if (s->detail >= 0) {                   /* detail page */
        int app = s->detail;
        struct rect back = back_rect(), pr = primary_rect(), rr = remove_rect();
        if (rect_has(&back, x, y)) {
            close_detail(s);
        } else if (rect_has(&pr, x, y)) {
            primary_action(conn, s, app);
        } else if (rect_has(&rr, x, y) && s->installed[app] &&
                   !s->app[app].info.system) {
            remove_action(conn, s, app);
        }
        return;
    }

    for (i = 0; i < SIDE_COUNT; i++) {      /* sidebar */
        struct rect er = side_rect(i);
        if (rect_has(&er, x, y)) {
            switch_side(s, i);
            return;
        }
    }

    {
        int ids[STORE_MAX_APPS], n = list_build(s, ids);
        int mode = store_mode(s), hit;

        if (scrollbar_click(s, n, x, y))
            return;

        if (mode == M_DISCOVER) {           /* the featured app */
            struct rect hr = hero_rect(), hb = hero_button_rect();
            if (rect_has(&hr, x, y)) {
                int fa = featured_index(s);
                if (rect_has(&hb, x, y))
                    primary_action(conn, s, fa);
                else
                    open_detail(s, fa);
                return;
            }
        }

        hit = hit_item(s, n, x, y);
        if (hit < 0)
            return;
        s->sel = hit;
        if (mode == M_INSTALLED) {
            int app = ids[hit];
            struct rect row = item_rect(s, hit), open_r, rem_r;
            int has_rem = row_buttons(s, app, &row, &open_r, &rem_r);
            if (rect_has(&open_r, x, y))
                open_action(conn, s, app);
            else if (has_rem && rect_has(&rem_r, x, y))
                remove_action(conn, s, app);
            else
                open_detail(s, app);
        } else {
            int app = ids[hit];
            struct rect card = item_rect(s, hit);
            struct rect br = card_button_rect(&card);
            if (rect_has(&br, x, y))
                primary_action(conn, s, app);
            else
                open_detail(s, app);
        }
    }
}

/* returns 1 to close the window */
static int on_key(struct omni_client_conn *conn, struct store *s,
                  const struct omni_client_event *e)
{
    int key = e->key;
    char ch = e->text;

    /* Ctrl+F (arrives as 0x06) or / starts a search */
    if (!s->search_focus && (ch == 0x06 || key == K_SLASH)) {
        s->search_focus = 1;
        s->blink = 1;
        s->detail = -1;
        return 0;
    }

    if (s->search_focus) {                  /* typing in the search box */
        s->blink = 1;
        if (key == K_ESC) {
            if (s->query[0]) {
                s->query[0] = '\0';
                query_changed(s);
            } else {
                s->search_focus = 0;
            }
        } else if (key == K_ENTER || key == K_KPENTER) {
            s->search_focus = 0;
        } else if (key == K_BACKSPACE) {
            size_t n = strlen(s->query);
            if (n) {
                s->query[n - 1] = '\0';
                query_changed(s);
            }
        } else if (ch >= 32 && ch < 127) {
            size_t n = strlen(s->query);
            if (n + 1 < sizeof(s->query)) {
                s->query[n] = ch;
                s->query[n + 1] = '\0';
                query_changed(s);
            }
        }
        return 0;
    }

    if ((ch == 'd' || ch == 'D' || ch == 0x04) && !s->search_focus) {
        s->dbg_open = !s->dbg_open;
        if (s->dbg_open)
            s->dbg_scroll = 0;
        return 0;
    }
    if (s->dbg_open) {
        if (key == K_ESC) {
            s->dbg_open = 0;
            return 0;
        }
        if (key == K_UP && s->dbg_scroll > 0)
            s->dbg_scroll--;
        else if (key == K_DOWN)
            s->dbg_scroll++;
        else if (key == K_PGUP)
            s->dbg_scroll -= 10;
        else if (key == K_PGDN)
            s->dbg_scroll += 10;
        return 0;
    }

    if (s->detail >= 0) {                   /* detail page */
        int app = s->detail;
        switch (key) {
        case K_ESC:
        case K_BACKSPACE:
            close_detail(s);
            break;
        case K_ENTER:
        case K_KPENTER:
        case K_SPACE:
            primary_action(conn, s, app);
            break;
        case K_DELETE:
            remove_action(conn, s, app);
            break;
        default:
            break;
        }
        return 0;
    }

    /* R tries the catalog fetch again after it failed */
    if ((key == K_R || ch == 'r' || ch == 'R') && s->cat_state == CAT_FAILED) {
        if (catalog_fetch_start(s) == 0) {
            snprintf(s->status, sizeof(s->status),
                     "Loading the App Store catalog...");
        } else {
            snprintf(s->status, sizeof(s->status),
                     "Couldn't load the App Store catalog. Press R to try again.");
        }
        return 0;
    }

    {
        int ids[STORE_MAX_APPS], n = list_build(s, ids);
        int cols = list_cols(s), rows = visible_rows(s);

        switch (key) {
        case K_ESC:
            if (s->query[0]) {
                s->query[0] = '\0';
                query_changed(s);
            } else {
                return 1;
            }
            break;
        case K_BACKSPACE:
            if (s->query[0]) {
                s->query[0] = '\0';
                query_changed(s);
            }
            break;
        case K_UP:
            move_sel(s, -cols);
            break;
        case K_DOWN:
            move_sel(s, cols);
            break;
        case K_LEFT:
            move_sel(s, -1);
            break;
        case K_RIGHT:
            move_sel(s, 1);
            break;
        case K_PGUP:
            move_sel(s, -cols * rows);
            break;
        case K_PGDN:
            move_sel(s, cols * rows);
            break;
        case K_HOME:
            if (n > 0) {
                s->sel = 0;
                clamp_sel(s);
            }
            break;
        case K_END:
            if (n > 0) {
                s->sel = n - 1;
                clamp_sel(s);
            }
            break;
        case K_ENTER:
        case K_KPENTER:
            if (n > 0 && s->sel >= 0 && s->sel < n)
                open_detail(s, ids[s->sel]);
            break;
        case K_SPACE:
        case K_DELETE:
            if (n > 0 && s->sel >= 0 && s->sel < n) {
                int app = ids[s->sel];
                if (key == K_DELETE || s->installed[app])
                    remove_action(conn, s, app);
                else
                    primary_action(conn, s, app);
            }
            break;
        default:
            break;
        }
    }
    return 0;
}

#ifndef OMNI_STORE_NO_MAIN
int main(void)
{
    struct omni_client_conn conn;
    struct store *s = &g_st;
    int h = WIN_H;

    memset(&conn, 0, sizeof(conn));
    if (omni_client_open(&conn, "App Store") < 0)
        return 127;
    if (conn.screen_h > 0 && h > conn.screen_h - OMNI_TASKBAR_H - 48)
        h = conn.screen_h - OMNI_TASKBAR_H - 48;   /* keep clear of the taskbar */
    if (h < 500)
        h = 500;                                /* fit the featured card */
    if (omni_client_window(&conn, "App Store", WIN_W, h) < 0) {
        omni_client_close(&conn);
        return 127;
    }
    omni_client_glass(&conn, OMNI_GLASS_LIGHT);
    omni_client_want_pointer(&conn);
    /* children (wget, omx and the apps opened here) must not keep the
     * window-manager connection open, and SIGCHLD stays at its default so
     * install_tick() can wait for them and omx can wait for Defender */
    if (conn.fd > 2)
        fcntl(conn.fd, F_SETFD, FD_CLOEXEC);

    memset(s, 0, sizeof(*s));
    s->h = h - OMNI_WM_TITLE_H;
    s->detail = -1;
    s->busy_i = -1;
    s->busy_pid = -1;
    s->cat_state = CAT_LOADING;
    s->cat_pid = -1;
    s->blink = 1;
    catalog_load_local(s);                      /* system apps first          */
    catalog_scan_local_pkgs(s);                 /* then sideloaded .omni apps */
    store_sync_installed(s);
    clamp_sel(s);
    log_msg("store: start, url=%s", store_url());
    (void)catalog_fetch_start(s);               /* catalog.txt from GitHub    */
    store_draw(&conn, s);

    for (;;) {
        struct omni_client_event e;
        struct pollfd pf;
        int timeout = (s->busy_i >= 0 || s->cat_pid > 0) ? 20 :
                      (s->search_focus ? 500 : -1);
        int pr, changed = 0, quit = 0, r;

        pf.fd = conn.fd;
        pf.events = POLLIN;
        pf.revents = 0;
        pr = poll(&pf, 1, timeout);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0) {
            if (s->busy_i < 0 && s->search_focus) {
                s->blink = !s->blink;           /* caret blink */
                changed = 1;
            }
        } else {
            while ((r = omni_client_poll(&conn, &e)) > 0) {
                if (e.type == 3) {              /* window closed */
                    quit = 1;
                    break;
                }
                if (s->busy_i >= 0)             /* let the install finish */
                    continue;
                if (e.type == 5) {              /* pointer moved */
                    if (!s->ptr_in || s->ptr_x != e.x || s->ptr_y != e.y) {
                        s->ptr_x = e.x;
                        s->ptr_y = e.y;
                        s->ptr_in = 1;
                        changed = 1;
                    }
                } else if (e.type == 4) {       /* wheel */
                    s->ptr_x = e.x;
                    s->ptr_y = e.y;
                    s->ptr_in = 1;
                    if (s->dbg_open && (e.key == 4 || e.key == 5)) {
                        s->dbg_scroll += (e.key == 4 ? -3 : 3);
                        changed = 1;
                    } else if ((e.key == 4 || e.key == 5) && s->detail < 0 &&
                               e.x >= SIDE_W && e.x < WIN_W && e.y >= TOP_H &&
                               e.y < s->h - FOOT_H) {
                        scroll_rows(s, e.key == 4 ? -1 : 1);
                        changed = 1;
                    }
                } else if (e.type == 2) {       /* mouse button */
                    s->ptr_x = e.x;
                    s->ptr_y = e.y;
                    s->ptr_in = 1;
                    if (e.pressed)
                        on_click(&conn, s, e.x, e.y);
                    changed = 1;
                } else if (e.type == 1 && e.pressed) {  /* key */
                    quit = on_key(&conn, s, &e);
                    if (quit)
                        break;
                    changed = 1;
                }
            }
            if (r < 0)
                quit = 1;
        }
        if (quit)
            break;
        if (catalog_tick(s))
            changed = 1;
        if (s->busy_i >= 0 && install_tick(s))
            changed = 1;
        if (s->busy_pid <= 0 && s->cat_pid <= 0)  /* reap apps we opened; the */
            while (waitpid(-1, NULL, WNOHANG) > 0) /* download/install/catalog fetch */
                ;                                  /* has its own child pid */
        if (changed)
            store_draw(&conn, s);
    }
    omni_client_close(&conn);
    return 0;
}
#endif
