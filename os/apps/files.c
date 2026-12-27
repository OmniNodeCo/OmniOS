/*
 * OmniOS — os/apps/files.c
 *
 * File Manager, in the style of Windows Explorer: a toolbar with Back,
 * Forward, Up and Refresh and a breadcrumb address bar, a Quick access
 * pane (Home, Desktop, Documents, Downloads, Pictures, This PC) and a
 * details list with Name, Date modified, Type and Size columns. Click a
 * column heading to sort. Double-click or Enter opens an item, Backspace
 * (or Up) goes to the parent folder, Left/Right go back and forward, F5
 * refreshes, typing a letter jumps to the next item starting with it and
 * Esc closes.
 *
 * Apps (.omni, shown with their own icon) and OmniScript/programs (.omx)
 * run through omx. Text and source files open in OmniOS Code, web pages
 * and pictures in the Browser - the built-in app when it is in the image,
 * otherwise the .omni package in the user's Apps folder (via omx), with a
 * message saying where to get it when it isn't installed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "app.h"
#include "../gui/omnipkg.h"

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#define WIN_W       860
#define WIN_H       540
#define TOP_H       46           /* toolbar with the navigation buttons */
#define SIDEBAR_W   168
#define COLS_H      28           /* column headings                    */
#define ROW_H       28
#define STATUS_H    28
#define MAXE        1024
#define HIST_MAX    32

/* Explorer-like palette */
#define C_TOOLBAR   0xf3f4f6
#define C_TOOL_LINE 0xdde3ea
#define C_SIDE      0xf3f5f9
#define C_SIDE_LINE 0xe2e8f0
#define C_SIDE_HOT  0xe8eef6
#define C_BG        0xffffff
#define C_HDR_BG    0xf8fafc
#define C_CARD      0xffffff
#define C_BORDER    0xe2e8f0
#define C_INK       0x0f172a
#define C_TEXT      0x1e293b
#define C_DIM       0x64748b
#define C_MUTE      0x94a3b8
#define C_ACCENT    0x2563eb
#define C_SEL       0xdbeafe
#define C_HOVER     0xf1f5f9
#define C_FOOT_BG   0xf1f3f7
#define C_ERR       0xc42b1c

/* details columns */
#define COL_NAME    0
#define COL_DATE    1
#define COL_TYPE    2
#define COL_SIZE    3
#define COL_COUNT   4
#define DATE_W      150
#define TYPE_W      120
#define SIZE_W      84
#define RIGHT_PAD   22

enum { TB_BACK, TB_FWD, TB_UP, TB_REFRESH, TB_COUNT };
enum { SIDE_HOME, SIDE_DESKTOP, SIDE_DOCS, SIDE_DOWNLOADS, SIDE_PICTURES,
       SIDE_PC, SIDE_COUNT };

struct rect { int x, y, w, h; };

struct entry {
    char name[256];
    int  dir;
    char kind;                      /* 'd' folder, 'f' file, 'c' device, 's' other */
    long long size;
    long long mtime;
    int  is_app;                    /* an .omni whose manifest we could read */
    uint32_t rgb;                   /* ... and its icon                    */
    char glyph;
};

static struct entry g_ents[MAXE];
static int  g_n, g_sel = -1, g_top;
static int  g_ndirs, g_nfiles;
static int  g_load_err;
static char g_cwd[PATH_MAX] = "/";
static char g_home[PATH_MAX] = "/";
static char g_status[220];
static int  g_status_err;

/* history: back and forward stacks of folders */
static char g_back[HIST_MAX][PATH_MAX];
static char g_fwd[HIST_MAX][PATH_MAX];
static int  g_nback, g_nfwd;

/* sorting */
static int  g_sort_col = COL_NAME;
static int  g_sort_desc;

/* window geometry (content coordinates), refreshed by layout() */
static int  g_w, g_ch;
static int  g_list_y, g_rows;
static struct rect g_tb[TB_COUNT];
static struct rect g_addr;
static struct rect g_side_rect[SIDE_COUNT];

/* breadcrumb segments of the address bar, clickable */
struct crumb { char label[128]; char path[PATH_MAX]; int x, w; };
static struct crumb g_crumbs[HIST_MAX];
static int  g_ncrumbs;

/* pointer (for hover highlights) */
static int  g_ptr_x, g_ptr_y, g_ptr_in;

/* pointer helpers are defined below */
static int ptr_in(const struct rect *r);

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int vtext_y(int y, int h, int size)
{
    return y + (h - size * 6 / 5) / 2;
}

static void clear_status(void)
{
    g_status[0] = '\0';
    g_status_err = 0;
}

static void set_status(const char *msg, int err)
{
    snprintf(g_status, sizeof(g_status), "%s", msg ? msg : "");
    g_status_err = err;
}

static int ptr_in(const struct rect *r)
{
    return g_ptr_in && g_ptr_x >= r->x && g_ptr_x < r->x + r->w &&
           g_ptr_y >= r->y && g_ptr_y < r->y + r->h;
}

static int ends(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcasecmp(s + a - b, suf) == 0;
}

static void path_join(const char *dir, const char *name, char *out, size_t n)
{
    if (strcmp(dir, "/") == 0)
        snprintf(out, n, "/%s", name);
    else
        snprintf(out, n, "%s/%s", dir, name);
}

static void parent_of(const char *path, char *out, size_t n)
{
    char tmp[PATH_MAX];
    char *s;
    snprintf(tmp, sizeof(tmp), "%s", path);
    s = strrchr(tmp, '/');
    if (!s || s == tmp) {
        snprintf(out, n, "/");
        return;
    }
    *s = '\0';
    snprintf(out, n, "%s", tmp);
}

static void base_of(const char *path, char *out, size_t n)
{
    const char *s = strrchr(path, '/');
    if (!s || !s[1]) {
        out[0] = '\0';
        return;
    }
    snprintf(out, n, "%s", s + 1);
}

static void human(long long b, char *out, size_t n)
{
    if (b < 1024)
        snprintf(out, n, "%lld B", b);
    else if (b < 1024 * 1024)
        snprintf(out, n, "%.1f KB", (double)b / 1024.0);
    else if (b < 1024LL * 1024 * 1024)
        snprintf(out, n, "%.1f MB", (double)b / (1024.0 * 1024.0));
    else if (b < 1024LL * 1024 * 1024 * 1024)
        snprintf(out, n, "%.1f GB", (double)b / (1024.0 * 1024.0 * 1024.0));
    else
        snprintf(out, n, "%.1f TB", (double)b / (1024.0 * 1024.0 * 1024.0 * 1024.0));
}

static void fmt_date(long long t, char *out, size_t n)
{
    time_t tt = (time_t)t;
    struct tm *tm;
    out[0] = '\0';
    if (t <= 0)
        return;
    tm = localtime(&tt);
    if (!tm)
        return;
    strftime(out, n, "%Y-%m-%d %H:%M", tm);
}

static void type_text(const struct entry *e, char *out, size_t n)
{
    const char *dot;
    char ext[16];
    size_t i, l;

    if (e->dir) {
        snprintf(out, n, "File folder");
        return;
    }
    if (ends(e->name, ".omni")) {
        snprintf(out, n, "OmniOS app");
        return;
    }
    if (ends(e->name, ".omx")) {
        snprintf(out, n, "OmniOS program");
        return;
    }
    if (ends(e->name, ".oms")) {
        snprintf(out, n, "OmniScript");
        return;
    }
    if (ends(e->name, ".txt")) {
        snprintf(out, n, "Text document");
        return;
    }
    if (ends(e->name, ".md")) {
        snprintf(out, n, "Markdown document");
        return;
    }
    if (ends(e->name, ".html") || ends(e->name, ".htm")) {
        snprintf(out, n, "HTML document");
        return;
    }
    if (ends(e->name, ".png") || ends(e->name, ".jpg") ||
        ends(e->name, ".jpeg") || ends(e->name, ".gif") ||
        ends(e->name, ".bmp")) {
        snprintf(out, n, "Image");
        return;
    }
    if (ends(e->name, ".c") || ends(e->name, ".h")) {
        snprintf(out, n, "C source");
        return;
    }
    if (ends(e->name, ".sh")) {
        snprintf(out, n, "Shell script");
        return;
    }
    if (ends(e->name, ".conf")) {
        snprintf(out, n, "Configuration");
        return;
    }
    if (ends(e->name, ".log")) {
        snprintf(out, n, "Log file");
        return;
    }
    if (ends(e->name, ".json")) {
        snprintf(out, n, "JSON file");
        return;
    }
    if (ends(e->name, ".csv")) {
        snprintf(out, n, "CSV file");
        return;
    }
    if (ends(e->name, ".py")) {
        snprintf(out, n, "Python script");
        return;
    }
    if (ends(e->name, ".iso")) {
        snprintf(out, n, "Disc image");
        return;
    }
    if (e->kind == 'c') {
        snprintf(out, n, "Device");
        return;
    }
    if (e->kind == 's') {
        snprintf(out, n, "Special file");
        return;
    }
    dot = strrchr(e->name, '.');
    if (dot && dot != e->name && dot[1]) {
        l = strlen(dot + 1);
        if (l > 6)
            l = 6;
        for (i = 0; i < l; i++) {
            char c = dot[1 + i];
            if (c >= 'a' && c <= 'z')
                c = (char)(c - 'a' + 'A');
            ext[i] = c;
        }
        ext[l] = '\0';
        snprintf(out, n, "%s file", ext);
    } else {
        snprintf(out, n, "File");
    }
}

/* ------------------------------------------------------------------ */
/* listing                                                            */
/* ------------------------------------------------------------------ */

static int sort_cmp(const void *pa, const void *pb)
{
    const struct entry *a = pa, *b = pb;
    int c = 0;

    if (a->dir != b->dir)
        return b->dir - a->dir;             /* folders first */
    switch (g_sort_col) {
    case COL_DATE:
        if (a->mtime != b->mtime)
            c = a->mtime < b->mtime ? -1 : 1;
        break;
    case COL_TYPE: {
        char ta[48], tb[48];
        type_text(a, ta, sizeof(ta));
        type_text(b, tb, sizeof(tb));
        c = strcasecmp(ta, tb);
        break;
    }
    case COL_SIZE:
        if (a->size != b->size)
            c = a->size < b->size ? -1 : 1;
        break;
    default:
        break;
    }
    if (c == 0)
        c = strcasecmp(a->name, b->name);
    if (c == 0)
        c = strcmp(a->name, b->name);
    return g_sort_desc ? -c : c;
}

static void load(void)
{
    DIR *d;
    struct dirent *de;

    g_n = g_ndirs = g_nfiles = 0;
    g_load_err = 0;
    d = opendir(g_cwd);
    if (!d) {
        g_load_err = 1;
        return;
    }
    while ((de = readdir(d)) != NULL && g_n < MAXE) {
        char path[PATH_MAX * 2];
        struct stat st;
        struct entry *e = &g_ents[g_n];
        int ok;

        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        path_join(g_cwd, de->d_name, path, sizeof(path));
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        ok = stat(path, &st) == 0;          /* follows symlinks */
        e->dir = ok && S_ISDIR(st.st_mode);
        e->size = (ok && S_ISREG(st.st_mode)) ? (long long)st.st_size : 0;
        e->mtime = ok ? (long long)st.st_mtime : 0;
        e->kind = e->dir ? 'd'
                : !ok || S_ISREG(st.st_mode) ? 'f'
                : (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) ? 'c' : 's';
        if (!e->dir && ends(e->name, ".omni")) {
            struct omni_pkg_info info;
            if (omni_pkg_read_info(path, &info) == 0) {
                e->is_app = 1;
                e->rgb = info.rgb ? info.rgb : 0x6366f1;
                e->glyph = info.glyph ? info.glyph :
                           (info.name[0] ? info.name[0] : '?');
                omni_pkg_free(&info);
            }
        }
        if (e->dir)
            g_ndirs++;
        else
            g_nfiles++;
        g_n++;
    }
    closedir(d);
    qsort(g_ents, (size_t)g_n, sizeof(g_ents[0]), sort_cmp);
}

static int find_entry(const char *name)
{
    int i;
    if (!name || !name[0])
        return -1;
    for (i = 0; i < g_n; i++)
        if (strcmp(g_ents[i].name, name) == 0)
            return i;
    return -1;
}

static void ensure_visible(void)
{
    int max_top;

    if (g_sel < 0 || g_n <= 0)
        return;
    if (g_sel < g_top)
        g_top = g_sel;
    if (g_sel >= g_top + g_rows)
        g_top = g_sel - g_rows + 1;
    max_top = g_n - g_rows;
    if (max_top < 0)
        max_top = 0;
    if (g_top > max_top)
        g_top = max_top;
    if (g_top < 0)
        g_top = 0;
}

/* set the current folder, reload it and keep `reselect` selected */
static int set_path(const char *path, const char *reselect)
{
    struct stat st;
    char rp[PATH_MAX];

    if (!path || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_status("This folder isn't available.", 1);
        return 0;
    }
    if (!realpath(path, rp))
        snprintf(rp, sizeof(rp), "%s", path);
    snprintf(g_cwd, sizeof(g_cwd), "%s", rp);
    load();
    g_top = 0;
    g_sel = find_entry(reselect);
    if (g_sel < 0)
        g_sel = g_n > 0 ? 0 : -1;
    if (g_sel >= g_rows)
        g_top = g_sel - g_rows / 2;
    ensure_visible();
    clear_status();
    return 1;
}

static void hist_push(char hist[][PATH_MAX], int *n, const char *path)
{
    int i;
    if (*n >= HIST_MAX) {
        for (i = 0; i + 1 < HIST_MAX; i++)
            memcpy(hist[i], hist[i + 1], PATH_MAX);
        *n = HIST_MAX - 1;
    }
    snprintf(hist[(*n)++], PATH_MAX, "%s", path);
}

/* ------------------------------------------------------------------ */
/* geometry                                                           */
/* ------------------------------------------------------------------ */

static int col_date_x(void) { return g_w - RIGHT_PAD - SIZE_W - TYPE_W - DATE_W; }
static int col_type_x(void) { return col_date_x() + DATE_W; }
static int col_size_x(void) { return col_type_x() + TYPE_W; }
static int col_name_x(void) { return SIDEBAR_W + 18; }     /* the icon */
static int col_name_tx(void) { return col_name_x() + 26; } /* the text */
static int col_name_w(void) { return col_date_x() - col_name_tx() - 10; }

static void layout(const struct app_win *a)
{
    int i, rows;

    g_w = a->t.w;
    g_ch = a->t.ch;
    for (i = 0; i < TB_COUNT; i++) {
        g_tb[i].x = 10 + i * 38;
        g_tb[i].y = 9;
        g_tb[i].w = 32;
        g_tb[i].h = 28;
    }
    g_addr.x = 10 + TB_COUNT * 38 + 4;
    g_addr.y = 8;
    g_addr.w = g_w - g_addr.x - 14;
    if (g_addr.w < 120)
        g_addr.w = 120;
    g_addr.h = 30;
    for (i = 0; i < SIDE_COUNT; i++) {
        g_side_rect[i].x = 8;
        g_side_rect[i].y = TOP_H + 34 + i * 36;
        g_side_rect[i].w = SIDEBAR_W - 16;
        g_side_rect[i].h = 32;
    }
    g_list_y = TOP_H + COLS_H;
    rows = (g_ch - STATUS_H - g_list_y) / ROW_H;
    if (rows < 1)
        rows = 1;
    g_rows = rows;
}

/* ------------------------------------------------------------------ */
/* drawing                                                            */
/* ------------------------------------------------------------------ */

static const struct {
    const char *label;
    const char *sub;
    char glyph;
    uint32_t color;
} g_side_defs[SIDE_COUNT] = {
    { "Home",      NULL,        'H', 0x3b82f6 },
    { "Desktop",   "Desktop",   'D', 0x0ea5e9 },
    { "Documents", "Documents", 'N', 0x8b5cf6 },
    { "Downloads", "Downloads", 'v', 0x10b981 },
    { "Pictures",  "Pictures",  'P', 0xf59e0b },
    { "This PC",   NULL,        'm', 0x64748b },
};

static void side_path(int i, char *out, size_t n)
{
    if (i == SIDE_PC)
        snprintf(out, n, "/");
    else if (i == SIDE_HOME)
        snprintf(out, n, "%s", g_home);
    else
        snprintf(out, n, "%s/%s", g_home, g_side_defs[i].sub);
}

static void draw_nav_icon(struct omni_client_conn *c, const struct rect *r,
                          int which, uint32_t color)
{
    int cx = r->x + r->w / 2, cy = r->y + r->h / 2, i;

    switch (which) {
    case TB_BACK:
        for (i = 0; i <= 6; i++)
            omni_client_fill(c, cx - 8 + i, cy - 1 - i, 1, 2 * i + 2, color);
        omni_client_fill(c, cx - 2, cy, 10, 2, color);
        break;
    case TB_FWD:
        for (i = 0; i <= 6; i++)
            omni_client_fill(c, cx + 8 - i, cy - 1 - i, 1, 2 * i + 2, color);
        omni_client_fill(c, cx - 7, cy, 10, 2, color);
        break;
    case TB_UP:
        for (i = 0; i <= 6; i++)
            omni_client_fill(c, cx - i, cy - 8 + i, 2 * i + 1, 1, color);
        omni_client_fill(c, cx - 1, cy - 2, 2, 10, color);
        break;
    default: {                          /* refresh: a ring with an arrow */
        static const signed char ring[][2] = {
            { 6, 0 }, { 5, 3 }, { 3, 5 }, { 0, 6 }, { -3, 5 }, { -5, 3 },
            { -6, 0 }, { -5, -3 }, { -3, -5 },
        };
        for (i = 0; i < (int)(sizeof(ring) / sizeof(ring[0])); i++)
            omni_client_rfill(c, cx + ring[i][0] - 1, cy + ring[i][1] - 1,
                              3, 3, 1, color);
        omni_client_fill(c, cx + 1, cy - 7, 6, 2, color);
        omni_client_fill(c, cx + 5, cy - 7, 2, 5, color);
        break;
    }
    }
}

static int add_crumb(const char *label, const char *path, int *x, int limit)
{
    struct crumb *cr;
    int len, w;

    if (g_ncrumbs >= (int)(sizeof(g_crumbs) / sizeof(g_crumbs[0])))
        return 0;
    len = (int)strlen(label);
    w = len * 7 + 6;
    if (*x + w > limit && g_ncrumbs > 0)
        return 0;
    cr = &g_crumbs[g_ncrumbs++];
    snprintf(cr->label, sizeof(cr->label), "%s", label);
    snprintf(cr->path, sizeof(cr->path), "%s", path);
    cr->x = *x;
    cr->w = w;
    *x += w + 16;
    return 1;
}

static void build_crumbs(void)
{
    int x = g_addr.x + 10, limit = g_addr.x + g_addr.w - 10;
    const char *p = g_cwd;

    g_ncrumbs = 0;
    add_crumb("This PC", "/", &x, limit);
    while (*p) {
        const char *slash;
        size_t len, plen;
        char label[128], path[PATH_MAX];

        while (*p == '/')
            p++;
        if (!*p)
            break;
        slash = strchr(p, '/');
        len = slash ? (size_t)(slash - p) : strlen(p);
        if (len >= sizeof(label))
            len = sizeof(label) - 1;
        memcpy(label, p, len);
        label[len] = '\0';
        plen = (size_t)((p + len) - g_cwd);
        if (plen >= sizeof(path))
            plen = sizeof(path) - 1;
        memcpy(path, g_cwd, plen);
        path[plen] = '\0';
        if (!add_crumb(label, path, &x, limit))
            break;
        p += len;
    }
}

static void draw_address(struct omni_client_conn *c)
{
    struct rect r = g_addr;
    int i;

    omni_client_rfill(c, r.x, r.y, r.w, r.h, 9, C_BORDER);
    omni_client_rfill(c, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 8, C_CARD);
    build_crumbs();
    for (i = 0; i < g_ncrumbs; i++) {
        struct crumb *cr = &g_crumbs[i];
        struct rect hr;
        int hot;

        hr.x = cr->x - 5;
        hr.y = r.y + 3;
        hr.w = cr->w + 8;
        hr.h = r.h - 6;
        hot = ptr_in(&hr);
        if (hot)
            omni_client_rfill(c, hr.x, hr.y, hr.w, hr.h, 6, 0xeff6ff);
        omni_client_ftext(c, cr->x, vtext_y(r.y, r.h, 13), cr->w, OMNI_ALIGN_LEFT,
                          13, 0, hot ? C_ACCENT : C_TEXT, cr->label);
        if (i + 1 < g_ncrumbs)
            omni_client_ftext(c, cr->x + cr->w + 3, vtext_y(r.y, r.h, 13), 12,
                              OMNI_ALIGN_LEFT, 13, 0, C_MUTE, ">");
    }
}

static void draw_toolbar(struct omni_client_conn *c)
{
    int i;

    omni_client_fill(c, 0, 0, g_w, TOP_H, C_TOOLBAR);
    omni_client_fill(c, 0, TOP_H - 1, g_w, 1, C_TOOL_LINE);
    for (i = 0; i < TB_COUNT; i++) {
        struct rect *r = &g_tb[i];
        int enabled = i == TB_BACK ? g_nback > 0 :
                      i == TB_FWD ? g_nfwd > 0 :
                      i == TB_UP ? strcmp(g_cwd, "/") != 0 : 1;
        int hot = enabled && ptr_in(r);
        if (hot)
            omni_client_rfill(c, r->x, r->y, r->w, r->h, 8, 0xe2e8f0);
        draw_nav_icon(c, r, i, enabled ? C_TEXT : 0xbec9d6);
    }
    draw_address(c);
}

static void draw_sidebar(struct omni_client_conn *c)
{
    int i, h = g_ch - TOP_H - STATUS_H;

    omni_client_fill(c, 0, TOP_H, SIDEBAR_W, h, C_SIDE);
    omni_client_fill(c, SIDEBAR_W - 1, TOP_H, 1, h, C_SIDE_LINE);
    omni_client_ftext(c, 20, TOP_H + 16, SIDEBAR_W - 40, OMNI_ALIGN_LEFT, 10, 1,
                      C_MUTE, "Quick access");
    for (i = 0; i < SIDE_COUNT; i++) {
        struct rect *r = &g_side_rect[i];
        char p[PATH_MAX];
        int active, hot;

        side_path(i, p, sizeof(p));
        active = strcmp(g_cwd, p) == 0;
        hot = ptr_in(r);
        if (active) {
            omni_client_rfill(c, r->x, r->y, r->w, r->h, 8, C_CARD);
            omni_client_rfill(c, r->x + 3, r->y + 8, 3, r->h - 16, 2, C_ACCENT);
        } else if (hot) {
            omni_client_rfill(c, r->x, r->y, r->w, r->h, 8, C_SIDE_HOT);
        }
        omni_client_icon(c, r->x + 12, r->y + 7, 18, g_side_defs[i].color,
                         g_side_defs[i].glyph);
        omni_client_ftext(c, r->x + 40, vtext_y(r->y, r->h, 13), r->w - 46,
                          OMNI_ALIGN_LEFT, 13, active ? 1 : 0,
                          active ? C_INK : C_TEXT, g_side_defs[i].label);
    }
}

static void draw_entry_icon(struct omni_client_conn *c, const struct entry *e,
                            int x, int y)
{
    if (e->dir) {                       /* folder: tab + body */
        omni_client_rfill(c, x, y + 1, 8, 5, 2, 0xd97706);
        omni_client_rfill(c, x, y + 3, 18, 14, 3, 0xfbbf24);
    } else if (e->is_app && e->glyph) { /* an .omni app: its own icon */
        omni_client_icon(c, x, y, 18, e->rgb, e->glyph);
    } else {                            /* page with text lines */
        omni_client_rfill(c, x + 2, y, 14, 17, 2, 0xcbd5e1);
        omni_client_fill(c, x + 5, y + 5, 8, 1, 0x64748b);
        omni_client_fill(c, x + 5, y + 8, 8, 1, 0x64748b);
        omni_client_fill(c, x + 5, y + 11, 5, 1, 0x64748b);
    }
}

static void draw_col_header(struct omni_client_conn *c)
{
    static const char *const labels[COL_COUNT] = {
        "Name", "Date modified", "Type", "Size"
    };
    int xs[COL_COUNT] = { col_name_tx(), col_date_x(), col_type_x(), col_size_x() };
    int ws[COL_COUNT] = { col_name_w(), DATE_W - 8, TYPE_W - 8, SIZE_W };
    int i;

    for (i = 0; i < COL_COUNT; i++) {
        char lbl[40];
        int align = i == COL_SIZE ? OMNI_ALIGN_RIGHT : OMNI_ALIGN_LEFT;
        if (i == g_sort_col)
            snprintf(lbl, sizeof(lbl), "%s%s", labels[i],
                     g_sort_desc ? " v" : " ^");
        else
            snprintf(lbl, sizeof(lbl), "%s", labels[i]);
        omni_client_ftext(c, xs[i], vtext_y(TOP_H, COLS_H, 11), ws[i], align,
                          11, 1, C_DIM, lbl);
    }
}

static void draw_scrollbar(struct omni_client_conn *c)
{
    int tx = g_w - 16, ty = g_list_y, th_total = g_rows * ROW_H;
    int th, tyy;

    if (g_n <= g_rows)
        return;
    th = th_total * g_rows / g_n;
    if (th < 24)
        th = 24;
    tyy = ty + (th_total - th) * g_top / (g_n - g_rows);
    omni_client_rfill(c, tx, ty, 9, th_total, 4, 0xf1f5f9);
    omni_client_rfill(c, tx, tyy, 9, th, 4, 0xcbd5e1);
}

static void draw_listing(struct omni_client_conn *c)
{
    int x0 = SIDEBAR_W, pw = g_w - x0, i;

    omni_client_fill(c, x0, TOP_H, pw, g_ch - TOP_H - STATUS_H, C_BG);
    omni_client_fill(c, x0, TOP_H, pw, COLS_H, C_HDR_BG);
    omni_client_fill(c, x0, TOP_H + COLS_H - 1, pw, 1, C_BORDER);
    draw_col_header(c);

    if (g_n == 0) {
        const char *msg = g_load_err ?
            "You don't have permission to open this folder." :
            "This folder is empty.";
        omni_client_ftext(c, x0 + 24, g_list_y + 24, pw - 48, OMNI_ALIGN_LEFT,
                          13, 0, C_DIM, msg);
        return;
    }
    for (i = 0; i < g_rows && g_top + i < g_n; i++) {
        int idx = g_top + i;
        const struct entry *e = &g_ents[idx];
        int y = g_list_y + i * ROW_H;
        int ty = vtext_y(y, ROW_H, 13);
        int sel = idx == g_sel;
        int hot = !sel && g_ptr_in && g_ptr_x >= x0 && g_ptr_x < g_w - 18 &&
                  g_ptr_y >= y && g_ptr_y < y + ROW_H;
        char date[40], type[48], size[32];

        if (sel)
            omni_client_rfill(c, x0 + 6, y + 1, pw - 24, ROW_H - 2, 6, C_SEL);
        else if (hot)
            omni_client_rfill(c, x0 + 6, y + 1, pw - 24, ROW_H - 2, 6, C_HOVER);
        draw_entry_icon(c, e, col_name_x(), y + (ROW_H - 18) / 2);
        omni_client_ftext(c, col_name_tx(), ty, col_name_w(), OMNI_ALIGN_LEFT,
                          13, 0, sel ? C_INK : C_TEXT, e->name);
        fmt_date(e->mtime, date, sizeof(date));
        omni_client_ftext(c, col_date_x(), ty, DATE_W - 8, OMNI_ALIGN_LEFT,
                          13, 0, C_DIM, date);
        type_text(e, type, sizeof(type));
        omni_client_ftext(c, col_type_x(), ty, TYPE_W - 8, OMNI_ALIGN_LEFT,
                          13, 0, C_DIM, type);
        if (!e->dir) {
            human(e->size, size, sizeof(size));
            omni_client_ftext(c, col_size_x(), ty, SIZE_W, OMNI_ALIGN_RIGHT,
                              13, 0, C_DIM, size);
        }
    }
    draw_scrollbar(c);
}

static void draw_status(struct omni_client_conn *c)
{
    int y = g_ch - STATUS_H;
    char left[256], name[80], type[48];
    uint32_t lcolor = C_DIM;

    omni_client_fill(c, 0, y, g_w, STATUS_H, C_FOOT_BG);
    omni_client_fill(c, 0, y, g_w, 1, C_TOOL_LINE);

    if (g_status[0]) {
        snprintf(left, sizeof(left), "%s", g_status);
        lcolor = g_status_err ? C_ERR : C_ACCENT;
    } else if (g_sel >= 0 && g_sel < g_n) {
        const struct entry *e = &g_ents[g_sel];
        size_t l = sizeof(name);
        if (strlen(e->name) + 1 < l)
            snprintf(name, sizeof(name), "%s", e->name);
        else
            snprintf(name, sizeof(name), "%.40s...", e->name);
        type_text(e, type, sizeof(type));
        if (e->dir) {
            snprintf(left, sizeof(left), "Selected: %s   (%s)", name, type);
        } else {
            char sz[32];
            human(e->size, sz, sizeof(sz));
            snprintf(left, sizeof(left), "Selected: %s   (%s, %s)", name, type, sz);
        }
    } else {
        snprintf(left, sizeof(left), "%d folder%s, %d file%s",
                 g_ndirs, g_ndirs == 1 ? "" : "s",
                 g_nfiles, g_nfiles == 1 ? "" : "s");
    }
    omni_client_ftext(c, 14, vtext_y(y, STATUS_H, 11), g_w - 300, OMNI_ALIGN_LEFT,
                      11, 0, lcolor, left);
    omni_client_ftext(c, g_w - 330, vtext_y(y, STATUS_H, 11), 318,
                      OMNI_ALIGN_RIGHT, 11, 0, C_MUTE,
                      "Double-click: open   Backspace: up   F5: refresh");
}

static void draw(struct app_win *a)
{
    struct omni_client_conn *c = &a->t.conn;
    static char shown_title[300];
    char title[300], base[256];

    layout(a);
    base_of(g_cwd, base, sizeof(base));
    snprintf(title, sizeof(title), "%s - File Manager", base[0] ? base : "This PC");
    if (strcmp(title, shown_title) != 0) {
        snprintf(shown_title, sizeof(shown_title), "%s", title);
        omni_client_title(c, title);
    }
    omni_client_fill(c, 0, 0, g_w, g_ch, C_BG);
    draw_toolbar(c);
    draw_sidebar(c);
    draw_listing(c);
    draw_status(c);
}

/* ------------------------------------------------------------------ */
/* navigation                                                         */
/* ------------------------------------------------------------------ */

static void nav_new(struct app_win *a, const char *path, const char *reselect)
{
    struct stat st;
    char rp[PATH_MAX], old[PATH_MAX];

    if (!path || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_status("This folder isn't available.", 1);
        draw(a);
        return;
    }
    if (!realpath(path, rp))
        snprintf(rp, sizeof(rp), "%s", path);
    if (strcmp(rp, g_cwd) == 0) {           /* same folder: reload it */
        (void)set_path(rp, reselect);
        draw(a);
        return;
    }
    snprintf(old, sizeof(old), "%s", g_cwd);
    if (!set_path(rp, reselect)) {
        draw(a);
        return;
    }
    hist_push(g_back, &g_nback, old);
    g_nfwd = 0;
    draw(a);
}

static void nav_back(struct app_win *a)
{
    char target[PATH_MAX], cur[PATH_MAX], child[256];

    if (g_nback <= 0)
        return;
    snprintf(target, sizeof(target), "%s", g_back[g_nback - 1]);
    snprintf(cur, sizeof(cur), "%s", g_cwd);
    base_of(cur, child, sizeof(child));
    if (set_path(target, child)) {
        g_nback--;
        hist_push(g_fwd, &g_nfwd, cur);
    }
    draw(a);
}

static void nav_forward(struct app_win *a)
{
    char target[PATH_MAX], cur[PATH_MAX], child[256];

    if (g_nfwd <= 0)
        return;
    snprintf(target, sizeof(target), "%s", g_fwd[g_nfwd - 1]);
    snprintf(cur, sizeof(cur), "%s", g_cwd);
    base_of(cur, child, sizeof(child));
    if (set_path(target, child)) {
        g_nfwd--;
        hist_push(g_back, &g_nback, cur);
    }
    draw(a);
}

static void nav_up(struct app_win *a)
{
    char parent[PATH_MAX], child[256];

    if (strcmp(g_cwd, "/") == 0)
        return;
    parent_of(g_cwd, parent, sizeof(parent));
    base_of(g_cwd, child, sizeof(child));
    nav_new(a, parent, child);
}

static void refresh_dir(struct app_win *a)
{
    char cur[PATH_MAX], keep[256] = "";

    snprintf(cur, sizeof(cur), "%s", g_cwd);
    if (g_sel >= 0 && g_sel < g_n)
        snprintf(keep, sizeof(keep), "%s", g_ents[g_sel].name);
    (void)set_path(cur, keep);
    draw(a);
}

/* ------------------------------------------------------------------ */
/* opening files                                                      */
/* ------------------------------------------------------------------ */

static void user_pkg_path(const char *id, char *out, size_t n)
{
    char dir[PATH_MAX];
    omni_pkg_user_dir(dir, sizeof(dir));
    snprintf(out, n, "%s/%s.omni", dir, id);
}

/* the built-in app in /usr/bin, or the .omni package in the user's Apps
 * folder (run with omx): 1 if one of them is there */
static int resolve_app(const char *bin, const char *id, char *app, size_t an,
                       char *pkg, size_t pn, int *via_omx)
{
    if (access(bin, X_OK) == 0) {
        snprintf(app, an, "%s", bin);
        *via_omx = 0;
        return 1;
    }
    user_pkg_path(id, pkg, pn);
    if (access(pkg, R_OK) == 0 && access("/usr/bin/omx", X_OK) == 0) {
        snprintf(app, an, "%s", "/usr/bin/omx");
        *via_omx = 1;
        return 1;
    }
    return 0;
}

/* start app [arg1 [arg2]] in its own session; 0 on success */
static int spawn_cmd(const char *app, const char *arg1, const char *arg2)
{
    pid_t pid = fork();

    if (pid < 0)
        return -1;
    if (pid == 0) {
        setsid();
        if (arg2)
            execl(app, app, arg1, arg2, (char *)NULL);
        else if (arg1)
            execl(app, app, arg1, (char *)NULL);
        else
            execl(app, app, (char *)NULL);
        _exit(127);
    }
    return 0;
}

/* open a file with what suits it: OmniOS apps (.omni) and programs (.omx)
 * run through omx, OmniScript and text open in OmniOS Code, web pages and
 * pictures in the Browser */
static void open_file(struct app_win *a, const char *name)
{
    char path[PATH_MAX * 2], url[PATH_MAX * 2 + 16];
    char app[PATH_MAX], pkg[PATH_MAX];
    unsigned char magic[12] = { 0 };
    FILE *f;
    int via_omx = 0, kind = 0, r;

    path_join(g_cwd, name, path, sizeof(path));
    if ((f = fopen(path, "rb")) != NULL) {
        if (fread(magic, 1, sizeof(magic), f) != sizeof(magic))
            magic[0] = 0;
        fclose(f);
    }

    if (omni_pkg_is(magic, 12) || ends(name, ".omni") ||
        (magic[0] == 0x89 && !memcmp(magic + 1, "OMX", 3))) {
        if (access("/usr/bin/omx", X_OK) != 0) {
            set_status("The OmniOS app runner (omx) isn't available.", 1);
            draw(a);
            return;
        }
        r = spawn_cmd("/usr/bin/omx", path, NULL);
        if (r != 0) {
            char msg[200];
            snprintf(msg, sizeof(msg), "Couldn't open %s: %s.", name,
                     strerror(errno));
            set_status(msg, 1);
        } else {
            clear_status();
        }
        draw(a);
        return;
    }

    if (ends(name, ".oms") || ends(name, ".txt") || ends(name, ".md") ||
        ends(name, ".sh") || ends(name, ".conf") || ends(name, ".log") ||
        ends(name, ".c") || ends(name, ".h") || ends(name, ".py") ||
        ends(name, ".json") || ends(name, ".csv"))
        kind = 2;
    else if (ends(name, ".html") || ends(name, ".htm") ||
             ends(name, ".png") || ends(name, ".jpg") ||
             ends(name, ".jpeg") || ends(name, ".gif") ||
             ends(name, ".bmp"))
        kind = 3;

    if (kind == 2) {
        if (!resolve_app("/usr/bin/omnios-code", "code", app, sizeof(app),
                         pkg, sizeof(pkg), &via_omx)) {
            set_status("OmniOS Code isn't installed. Get it from the App Store to open text files.", 1);
            draw(a);
            return;
        }
        if (via_omx) {
            r = spawn_cmd("/usr/bin/omx", pkg, path);
        } else {
            r = spawn_cmd(app, path, NULL);
        }
    } else if (kind == 3) {
        if (!resolve_app("/usr/bin/omnios-browser", "browser", app, sizeof(app),
                         pkg, sizeof(pkg), &via_omx)) {
            set_status("The Browser isn't installed. Get it from the App Store to open web pages and pictures.", 1);
            draw(a);
            return;
        }
        snprintf(url, sizeof(url), "file://%s", path);
        if (via_omx) {
            r = spawn_cmd("/usr/bin/omx", pkg, url);
        } else {
            r = spawn_cmd(app, url, NULL);
        }
    } else {
        char msg[200];
        snprintf(msg, sizeof(msg),
                 "File Manager can't open \"%.60s\": no app is associated with this file type.", name);
        set_status(msg, 1);
        draw(a);
        return;
    }
    if (r != 0) {
        char msg[200];
        snprintf(msg, sizeof(msg), "Couldn't open %s: %s.", name, strerror(errno));
        set_status(msg, 1);
    } else {
        clear_status();
    }
    draw(a);
}

static void open_entry(struct app_win *a, int idx)
{
    if (idx < 0 || idx >= g_n)
        return;
    if (g_ents[idx].dir) {
        char path[PATH_MAX];
        path_join(g_cwd, g_ents[idx].name, path, sizeof(path));
        nav_new(a, path, NULL);
    } else {
        open_file(a, g_ents[idx].name);
    }
}

/* ------------------------------------------------------------------ */
/* input                                                              */
/* ------------------------------------------------------------------ */

static void select_row(struct app_win *a, int sel)
{
    if (g_n <= 0) {
        g_sel = -1;
        draw(a);
        return;
    }
    if (sel < 0)
        sel = 0;
    if (sel >= g_n)
        sel = g_n - 1;
    g_sel = sel;
    clear_status();
    ensure_visible();
    draw(a);
}

static void type_jump(struct app_win *a, int ch)
{
    int start = g_sel < 0 ? 0 : (g_sel + 1) % g_n, pass;
    char lc = (char)tolower((unsigned char)ch);

    for (pass = 0; pass < g_n; pass++) {
        int i = (start + pass) % g_n;
        if (tolower((unsigned char)g_ents[i].name[0]) == lc) {
            select_row(a, i);
            return;
        }
    }
}

static void sort_by(struct app_win *a, int col)
{
    char keep[256] = "";

    if (g_sel >= 0 && g_sel < g_n)
        snprintf(keep, sizeof(keep), "%s", g_ents[g_sel].name);
    if (g_sort_col == col)
        g_sort_desc = !g_sort_desc;
    else {
        g_sort_col = col;
        g_sort_desc = 0;
    }
    load();
    g_top = 0;
    g_sel = find_entry(keep);
    if (g_sel < 0)
        g_sel = g_n > 0 ? 0 : -1;
    ensure_visible();
    clear_status();
    draw(a);
}

static int g_last_row = -1;
static long long g_last_click;

static void on_click(struct app_win *a, int x, int y)
{
    int i;

    for (i = 0; i < TB_COUNT; i++) {
        if (!ptr_in(&g_tb[i]))
            continue;
        switch (i) {
        case TB_BACK:    nav_back(a); break;
        case TB_FWD:     nav_forward(a); break;
        case TB_UP:      nav_up(a); break;
        case TB_REFRESH: refresh_dir(a); break;
        default: break;
        }
        return;
    }
    for (i = 0; i < g_ncrumbs; i++) {
        struct crumb *cr = &g_crumbs[i];
        if (x >= cr->x - 5 && x < cr->x + cr->w + 5 &&
            y >= g_addr.y && y < g_addr.y + g_addr.h) {
            nav_new(a, cr->path, NULL);
            return;
        }
    }
    for (i = 0; i < SIDE_COUNT; i++) {
        if (ptr_in(&g_side_rect[i])) {
            char p[PATH_MAX];
            side_path(i, p, sizeof(p));
            nav_new(a, p, NULL);
            return;
        }
    }
    if (x >= SIDEBAR_W && y >= TOP_H && y < TOP_H + COLS_H) {
        int col;
        if (x < col_date_x())
            col = COL_NAME;
        else if (x < col_type_x())
            col = COL_DATE;
        else if (x < col_size_x())
            col = COL_TYPE;
        else
            col = COL_SIZE;
        sort_by(a, col);
        return;
    }
    if (x >= SIDEBAR_W && y >= g_list_y && x < g_w - 16) {
        int row = (y - g_list_y) / ROW_H;
        if (row >= 0 && row < g_rows && g_top + row < g_n) {
            int idx = g_top + row;
            long long t = now_ms();
            if (idx == g_last_row && t - g_last_click < 500) {
                g_last_row = -1;
                g_sel = idx;
                open_entry(a, idx);
            } else {
                g_last_row = idx;
                g_last_click = t;
                g_sel = idx;
                clear_status();
                draw(a);
            }
        } else if (g_sel != -1) {
            g_sel = -1;
            clear_status();
            draw(a);
        }
        return;
    }
}

static int on_key(struct app_win *a, const struct omni_client_event *e)
{
    int key = e->key;
    char ch = e->text;
    int base = g_sel < 0 ? 0 : g_sel;

    switch (key) {
    case OMNI_KEY_ESC:
        return 1;
    case OMNI_KEY_UP:
        select_row(a, base - 1);
        break;
    case OMNI_KEY_DOWN:
        select_row(a, base + 1);
        break;
    case OMNI_KEY_PAGEUP:
        select_row(a, base - g_rows);
        break;
    case OMNI_KEY_PAGEDOWN:
        select_row(a, base + g_rows);
        break;
    case OMNI_KEY_HOME:
        select_row(a, 0);
        break;
    case OMNI_KEY_END:
        select_row(a, g_n - 1);
        break;
    case OMNI_KEY_BACKSPACE:
        nav_up(a);
        break;
    case OMNI_KEY_LEFT:
        nav_back(a);
        break;
    case OMNI_KEY_RIGHT:
        nav_forward(a);
        break;
    case OMNI_KEY_F5:
        refresh_dir(a);
        break;
    case OMNI_KEY_ENTER:
    case OMNI_KEY_KPENTER:
        if (g_sel >= 0 && g_sel < g_n)
            open_entry(a, g_sel);
        break;
    default:
        if (ch >= 32 && ch < 127 && g_n > 0)
            type_jump(a, ch);
        break;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    struct app_win a;
    const char *home = getenv("HOME");
    struct stat st;
    char start[PATH_MAX] = "/";

    signal(SIGCHLD, SIG_IGN);              /* opened apps reap themselves */

    if (home && *home && strcmp(home, "/") != 0)
        snprintf(g_home, sizeof(g_home), "%s", home);
    else if (stat("/root", &st) == 0 && S_ISDIR(st.st_mode))
        snprintf(g_home, sizeof(g_home), "/root");
    else
        snprintf(g_home, sizeof(g_home), "/");

    /* start in the folder asked for, else the home folder */
    if (argc > 1 && stat(argv[1], &st) == 0 && S_ISDIR(st.st_mode))
        snprintf(start, sizeof(start), "%s", argv[1]);
    else if (stat(g_home, &st) == 0 && S_ISDIR(st.st_mode))
        snprintf(start, sizeof(start), "%s", g_home);

    app_init(&a, "File Manager", WIN_W, WIN_H);
    if (a.t.conn.fd < 0)
        return 127;
    if (a.t.conn.fd > 2)
        fcntl(a.t.conn.fd, F_SETFD, FD_CLOEXEC);  /* opened apps don't inherit it */
    omni_client_want_pointer(&a.t.conn);
    layout(&a);
    if (!set_path(start, NULL) && strcmp(start, "/") != 0)
        set_path("/", NULL);
    draw(&a);

    for (;;) {
        struct omni_client_event e;
        int r = app_wait(&a, -1), quit = 0;

        if (r < 0)
            break;
        if (r == 0)
            continue;
        while ((r = omni_client_poll(&a.t.conn, &e)) > 0) {
            if (e.type == 3) {                      /* window closed */
                quit = 1;
                break;
            } else if (e.type == 5) {               /* pointer moved */
                int moved = !g_ptr_in || g_ptr_x != e.x || g_ptr_y != e.y;
                g_ptr_x = e.x;
                g_ptr_y = e.y;
                g_ptr_in = 1;
                if (moved)
                    draw(&a);
            } else if (e.type == 4 && (e.key == 4 || e.key == 5)) {
                if (g_n > g_rows) {                 /* wheel: scroll the list */
                    int max_top = g_n - g_rows;
                    g_top += e.key == 4 ? -3 : 3;
                    if (g_top > max_top)
                        g_top = max_top;
                    if (g_top < 0)
                        g_top = 0;
                    if (g_sel >= 0) {
                        if (g_sel < g_top)
                            g_sel = g_top;
                        if (g_sel >= g_top + g_rows)
                            g_sel = g_top + g_rows - 1;
                    }
                    draw(&a);
                }
            } else if (e.type == 2 && e.pressed) {
                g_ptr_x = e.x;
                g_ptr_y = e.y;
                g_ptr_in = 1;
                on_click(&a, e.x, e.y);
            } else if (e.type == 1 && e.pressed) {
                if (on_key(&a, &e)) {
                    quit = 1;
                    break;
                }
            }
        }
        if (r < 0 || quit)
            break;
    }

    app_close(&a);
    return 0;
}
