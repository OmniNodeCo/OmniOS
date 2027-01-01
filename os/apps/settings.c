/*
 * OmniOS — os/apps/settings.c
 *
 * Settings, in the style of Windows 11: a navigation pane on the left and
 * pages of cards on the right.
 *
 *   System           display, processor, memory, uptime
 *   Network & internet  connection, IP address, DNS, traffic
 *   Personalization  wallpaper, accent colour, taskbar, desktop icons
 *   Apps             installed apps, link to the App Store
 *   Accounts         password, sign-in screen, lock automatically
 *   Time & language  time zone, 24-hour clock, seconds, date, language
 *   Notifications    update banners and the taskbar's update tray icon
 *   OmniOS Update    check / download / restart, pause, automatic updates,
 *                    history
 *   Reset            delete a disk and reinstall OmniOS (factory reset)
 *
 * Changes are saved to the settings file at once; the desktop applies them
 * within a second. Mouse: click anything. Keyboard: Up/Down change page,
 * Tab moves between controls, Left/Right adjust, Enter/Space activate,
 * Esc closes.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/reboot.h>
#include <sys/wait.h>

#include "../gui/account.h"
#include "../gui/catalog.h"
#include "../gui/client.h"
#include "../gui/netinfo.h"
#include "../gui/omnipkg.h"
#include "../gui/settings.h"
#include "../gui/theme.h"         /* the wallpapers, for the previews */
#include "../gui/updstat.h"
#include "../gui/wm.h"          /* OMNI_WM_TITLE_H */

#define WIN_W    800
#define WIN_H    700                /* less on small screens (main) */
#define NAV_W    232
#define PAD      24
#define CARD_X   (NAV_W + PAD)
#define BTN_H    30

/* a glass window: the frosted desktop shows through the navigation pane
 * and, a little less, the page; the cards on it are solid */
#define C_NAV    OMNI_SEE(0xf3f5f9, 148)
#define C_BG     OMNI_SEE(0xf7f8fa, 196)
#define C_CARD   0xffffff
#define C_BORDER 0xe2e5ea
#define C_INK    0x1b1f24
#define C_DIM    0x5f6b7a
#define C_SEL    OMNI_SEE(0xffffff, 178)   /* selected page: a lighter pane */
#define C_BTN    0xfbfbfc
#define C_BTN_BD 0xcfd4db
#define C_OK     0x15803d
#define C_ERR    0xc42b1c

enum { K_ESC = 1, K_BACKSPACE = 14, K_TAB = 15, K_ENTER = 28, K_SPACE = 57,
       K_KPENTER = 96, K_UP = 103, K_LEFT = 105, K_RIGHT = 106, K_DOWN = 108 };

enum { PG_SYSTEM, PG_NETWORK, PG_PERSONAL, PG_APPS, PG_ACCOUNTS, PG_TIME,
       PG_NOTIFY, PG_UPDATE, PG_RESET, PG_COUNT };
static const struct { const char *name; char icon; } g_pages[PG_COUNT] = {
    { "System", 'm' }, { "Network & internet", 'w' }, { "Personalization", 'p' },
    { "Apps", 'a' }, { "Accounts", 'u' }, { "Time & language", 't' },
    { "Notifications", 'U' }, { "OmniOS Update", 'U' }, { "Reset", 'R' },
};

/* clickable zones, rebuilt on every redraw */
enum { Z_NAV, Z_WALL, Z_ACCENT, Z_TOGGLE, Z_ZPREV, Z_ZNEXT, Z_BUTTON, Z_FIELD, Z_ALIGN, Z_DISK };
enum { T_CLOCK24, T_AUTOUPD, T_SIGNIN, T_DESKICONS, T_TRANSP,
       T_CLOCKSEC, T_TASKDATE, T_NOTIF, T_TRAYUPD, T_IDLELOCK };
enum { B_STORE, B_PW_OPEN, B_PW_SAVE, B_PW_CANCEL, B_UPD_CHECK, B_UPD_INSTALL,
       B_UPD_RESTART, B_UPD_PAUSE, B_UPD_RESUME, B_RESET_CANCEL, B_RESET_ERASE,
       B_RESET_REBOOT };

struct zone { int x, y, w, h, kind, arg; };

struct app {
    struct omni_client_conn c;
    int w, h;                       /* content size                      */
    int page;
    struct omni_settings set;
    struct zone z[72];
    int nz, focus;                  /* focus: zone index, -1 = none       */
    /* Accounts: password form */
    int pw_open, pw_field, pw_ok;
    char pw[3][64];                 /* current, new, confirm              */
    char pw_msg[96];
    /* OmniOS Update */
    struct omni_update_status us;
    /* Reset: erase a disk and reinstall OmniOS */
    int reset_disk;             /* index into the disk list, -1 = none      */
    int reset_confirm;          /* the ERASE confirmation is shown           */
    int reset_running;          /* omnios-install --auto is running           */
    int reset_ok;               /* the last reinstall finished successfully    */
    int reset_rc;               /* -1 running/unknown, 0 ok, else exit status */
    long long reset_t0;
    pid_t reset_pid;
    char reset_type[24];        /* the typed confirmation                    */
    char reset_status[160];
    char reset_lines[6][160];
    int reset_nlines;
};

static struct app g_a;

static uint32_t accent(const struct app *a)
{
    return omni_accents[a->set.accent % omni_accents_n].rgb;
}

static void add_zone(struct app *a, int x, int y, int w, int h, int kind, int arg)
{
    if (a->nz < (int)(sizeof(a->z) / sizeof(a->z[0]))) {
        struct zone *z = &a->z[a->nz++];
        z->x = x; z->y = y; z->w = w; z->h = h; z->kind = kind; z->arg = arg;
    }
}

/* ------------------------------------------------------------------ */
/* widgets                                                            */
/* ------------------------------------------------------------------ */

static int card_w(const struct app *a) { return a->w - NAV_W - 2 * PAD; }

static void card(struct app *a, int y, int h)
{
    omni_client_rfill(&a->c, CARD_X, y, card_w(a), h, 8, C_BORDER);
    omni_client_rfill(&a->c, CARD_X + 1, y + 1, card_w(a) - 2, h - 2, 7, C_CARD);
}

/* a one-line card: title + description on the left */
static void row_card(struct app *a, int y, int h, const char *title, const char *desc)
{
    card(a, y, h);
    omni_client_textt(&a->c, CARD_X + 18, y + (desc ? h / 2 - 11 : h / 2 - 4), C_INK, title);
    if (desc)
        omni_client_textt(&a->c, CARD_X + 18, y + h / 2 + 5, C_DIM, desc);
}

static void right_text(struct app *a, int y, uint32_t fg, const char *s)
{
    omni_client_textt_box(&a->c, CARD_X + 18, y, card_w(a) - 36, OMNI_ALIGN_RIGHT, fg, s);
}

/* right-aligned value that must not run into `left_chars` of card text */
static void right_fit(struct app *a, int y, uint32_t fg, const char *s, int left_chars)
{
    /* the card's own text is about 7 px a character */
    int left = 18 + left_chars * 7 + 24, w = card_w(a) - 18 - left;
    if (w < 40)
        w = 40;
    omni_client_textt_box(&a->c, CARD_X + card_w(a) - 18 - w, y, w, OMNI_ALIGN_RIGHT, fg, s);
}

static void toggle(struct app *a, int y, int on, int arg)      /* right-aligned */
{
    int x = CARD_X + card_w(a) - 18 - 44;
    struct omni_client_conn *c = &a->c;
    omni_client_textt(c, x - 36, y + 7, C_INK, on ? "On" : "Off");
    if (on) {
        omni_client_rfill(c, x, y, 44, 22, 11, accent(a));
        omni_client_rfill(c, x + 26, y + 4, 14, 14, 7, 0xffffff);
    } else {
        omni_client_rfill(c, x, y, 44, 22, 11, 0x7b8594);
        omni_client_rfill(c, x + 1, y + 1, 42, 20, 10, C_CARD);
        omni_client_rfill(c, x + 5, y + 5, 12, 12, 6, 0x5f6b7a);
    }
    add_zone(a, x, y, 44, 22, Z_TOGGLE, arg);
}

static void button(struct app *a, int x, int y, int w, const char *label,
                   int primary, int arg)
{
    struct omni_client_conn *c = &a->c;
    if (primary) {
        omni_client_rfill(c, x, y, w, BTN_H, 6, accent(a));
        omni_client_textt_box(c, x + 4, y + 11, w - 8, OMNI_ALIGN_CENTER, 0xffffff, label);
    } else {
        omni_client_rfill(c, x, y, w, BTN_H, 6, C_BTN_BD);
        omni_client_rfill(c, x + 1, y + 1, w - 2, BTN_H - 2, 5, C_BTN);
        omni_client_textt_box(c, x + 4, y + 11, w - 8, OMNI_ALIGN_CENTER, C_INK, label);
    }
    add_zone(a, x, y, w, BTN_H, Z_BUTTON, arg);
}

static void focus_ring(struct app *a)
{
    const struct zone *z;
    struct omni_client_conn *c = &a->c;
    if (a->focus < 0 || a->focus >= a->nz)
        return;
    z = &a->z[a->focus];
    omni_client_fill(c, z->x - 3, z->y - 3, z->w + 6, 2, C_INK);
    omni_client_fill(c, z->x - 3, z->y + z->h + 1, z->w + 6, 2, C_INK);
    omni_client_fill(c, z->x - 3, z->y - 3, 2, z->h + 6, C_INK);
    omni_client_fill(c, z->x + z->w + 1, z->y - 3, 2, z->h + 6, C_INK);
}

/* ------------------------------------------------------------------ */
/* system facts                                                       */
/* ------------------------------------------------------------------ */

static void read_line_of(const char *path, const char *key, char *out, size_t n)
{
    char line[256];
    size_t k = strlen(key);
    FILE *f = fopen(path, "r");
    out[0] = '\0';
    if (!f)
        return;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, key, k) == 0) {
            char *v = strchr(line, ':');
            if (v) {
                v++;
                while (*v == ' ' || *v == '\t')
                    v++;
                v[strcspn(v, "\n")] = '\0';
                snprintf(out, n, "%s", v);
            }
            break;
        }
    fclose(f);
}

static long meminfo_kb(const char *key)
{
    char v[64];
    read_line_of("/proc/meminfo", key, v, sizeof(v));
    return atol(v);
}

/* ------------------------------------------------------------------ */
/* pages                                                              */
/* ------------------------------------------------------------------ */

static void page_system(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    char host[64] = "omnios", s[128], cpu[96];
    long total = meminfo_kb("MemTotal"), avail = meminfo_kb("MemAvailable");
    double up = 0;
    FILE *f;
    int y = 62;

    gethostname(host, sizeof(host) - 1);
    card(a, y, 92);
    omni_client_icon(c, CARD_X + 18, y + 18, 56, 0x38bdf8, 'm');
    omni_client_text2(c, CARD_X + 92, y + 24, C_INK, host);
    snprintf(s, sizeof(s), "OmniOS %s", omni_update_running_version()[0] ?
             omni_update_running_version() : "(development build)");
    omni_client_textt(c, CARD_X + 92, y + 52, C_DIM, s);
    y += 104;

    snprintf(s, sizeof(s), "%d x %d", c->screen_w, c->screen_h);
    row_card(a, y, 52, "Display", "Screen resolution");
    right_text(a, y + 22, C_INK, s);
    y += 60;

    read_line_of("/proc/cpuinfo", "model name", cpu, sizeof(cpu));
    snprintf(s, sizeof(s), "%ld x %.60s", sysconf(_SC_NPROCESSORS_ONLN),
             cpu[0] ? cpu : "x86-64");
    row_card(a, y, 52, "Processor", "Cores and model");
    right_fit(a, y + 22, C_INK, s, 15);
    y += 60;

    snprintf(s, sizeof(s), "%ld MB used of %ld MB", (total - avail) / 1024, total / 1024);
    row_card(a, y, 52, "Memory", "Installed RAM");
    right_text(a, y + 22, C_INK, s);
    y += 60;

    if ((f = fopen("/proc/uptime", "r"))) {
        if (fscanf(f, "%lf", &up) != 1)
            up = 0;
        fclose(f);
    }
    snprintf(s, sizeof(s), "%ld h %02ld min", (long)up / 3600, ((long)up / 60) % 60);
    row_card(a, y, 52, "Uptime", "Time since OmniOS started");
    right_text(a, y + 22, C_INK, s);
    y += 60;

    row_card(a, y, 52, "Storage", "OmniOS runs from memory: changes last until you restart");
}

static void bytes_text(unsigned long long b, char *out, size_t n)
{
    if (b >= 1024ULL * 1024 * 1024)
        snprintf(out, n, "%.1f GB", (double)b / (1024.0 * 1024 * 1024));
    else if (b >= 1024ULL * 1024)
        snprintf(out, n, "%.1f MB", (double)b / (1024.0 * 1024));
    else
        snprintf(out, n, "%llu KB", b / 1024);
}

static void page_network(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    struct omni_netinfo n;
    char s[128], rx[32], tx[32];
    int y = 62, cw = card_w(a), i, up;
    const char *keys[7] = { "IPv4 address", "Subnet mask", "Default gateway", "DNS servers",
                            "Physical address (MAC)", "Link speed", "Sent / received" };
    const char *vals[7];
    char speed[32];

    omni_net_read(&n);
    up = n.state == NET_ONLINE || n.state == NET_LOCAL;
    card(a, y, 96);
    omni_client_icon(c, CARD_X + 18, y + 20, 56, 0x0ea5e9, 'w');
    omni_client_text2(c, CARD_X + 92, y + 26, C_INK,
                      n.state == NET_NO_ADAPTER ? "No network adapter" : "Ethernet");
    if (n.state == NET_NO_ADAPTER)
        snprintf(s, sizeof(s), "OmniOS didn't find a wired network adapter");
    else
        snprintf(s, sizeof(s), "%s - %s", omni_net_state_text(n.state), n.ifname);
    omni_client_textt(c, CARD_X + 92, y + 54, up ? C_OK : C_DIM, s);
    if (up) {
        int px = CARD_X + cw - 18 - 110;
        omni_client_rfill(c, px, y + 34, 110, 28, 14, 0xdcfce7);
        omni_client_rfill(c, px + 14, y + 44, 8, 8, 4, C_OK);
        omni_client_textt(c, px + 30, y + 44, C_OK, n.state == NET_ONLINE ? "Online" : "Local");
    }
    y += 108;

    bytes_text(n.rx, rx, sizeof(rx));
    bytes_text(n.tx, tx, sizeof(tx));
    snprintf(s, sizeof(s), "%s / %s", tx, rx);
    if (n.speed >= 1000 && n.speed % 1000 == 0)
        snprintf(speed, sizeof(speed), "%d Gbps", n.speed / 1000);
    else if (n.speed > 0)
        snprintf(speed, sizeof(speed), "%d Mbps", n.speed);
    else
        snprintf(speed, sizeof(speed), "-");
    vals[0] = n.ip[0] ? n.ip : "-";
    vals[1] = n.mask[0] ? n.mask : "-";
    vals[2] = n.gateway[0] ? n.gateway : "-";
    vals[3] = n.dns[0] ? n.dns : "-";
    vals[4] = n.mac[0] ? n.mac : "-";
    vals[5] = speed;
    vals[6] = s;
    card(a, y, 48 + 7 * 30);
    omni_client_textt(c, CARD_X + 18, y + 18, C_INK, "Properties");
    omni_client_fill(c, CARD_X + 18, y + 40, cw - 36, 1, C_BORDER);
    for (i = 0; i < 7; i++) {
        int ry = y + 48 + i * 30;
        omni_client_textt(c, CARD_X + 18, ry + 8, C_DIM, keys[i]);
        right_fit(a, ry + 8, C_INK, vals[i], 23);
    }
    y += 48 + 7 * 30 + 14;
    omni_client_textt(c, CARD_X + 4, y, C_DIM,
                      "OmniOS gets an address automatically (DHCP) as soon as a");
    omni_client_textt(c, CARD_X + 4, y + 14, C_DIM,
                      "network cable is connected; VMware's NAT network works as is.");
}

/* the wallpaper itself, drawn small (theme.c / scenes.c) with rounded
 * corners on the card's white, sent as pixels; kept for the next redraw */
static void wall_thumb(struct app *a, int x, int y, int w, int h, int i)
{
    static struct { int i, w, h; uint32_t *px; } cache[2 * TH_WALL_COUNT];
    static int ncache;
    uint32_t *px = NULL;
    int k;

    for (k = 0; k < ncache; k++)
        if (cache[k].i == i && cache[k].w == w && cache[k].h == h)
            px = cache[k].px;
    if (!px && (px = malloc((size_t)w * (size_t)h * sizeof(uint32_t))) != NULL) {
        int rad = w > 120 ? 8 : 6, cx, cy;
        th_wallpaper_style(px, w, h, i);
        for (cy = 0; cy < rad; cy++)                /* round the corners */
            for (cx = 0; cx < rad; cx++) {
                unsigned cov = th_corner_cov(cx, cy, rad);
                int xs[2] = { cx, w - 1 - cx }, ys[2] = { cy, h - 1 - cy }, m;
                for (m = 0; m < 4; m++) {
                    uint32_t *p = &px[(size_t)ys[m >> 1] * (size_t)w + (size_t)xs[m & 1]];
                    *p = th_blend(C_CARD, *p, cov);
                }
            }
        if (ncache < (int)(sizeof(cache) / sizeof(cache[0]))) {
            cache[ncache].i = i;
            cache[ncache].w = w;
            cache[ncache].h = h;
            cache[ncache++].px = px;
        }
    }
    if (px)
        omni_client_blit(&a->c, x, y, w, h, px, w);
}

static void page_personal(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    int y = 62, i, x0 = CARD_X + 18, cw = card_w(a);
    int tw = (cw - 36 - 5 * 8) / 6, th = tw * 5 / 8, rows = (omni_walls_n + 5) / 6;
    uint32_t ac = accent(a);
    char s[64];

    /* preview: a small desktop with a window and the taskbar */
    card(a, y, 128);
    wall_thumb(a, x0, y + 10, 180, 108, a->set.wallpaper);
    omni_client_rfill(c, x0 + 44, y + 28, 92, 54, 5, 0xffffff);
    omni_client_fill(c, x0 + 44 + 5, y + 28 + 12, 82, 1, C_BORDER);
    omni_client_rfill(c, x0 + 52, y + 48, 50, 5, 2, ac);
    omni_client_rfill(c, x0 + 52, y + 59, 68, 4, 2, C_BORDER);
    omni_client_fill(c, x0, y + 10 + 108 - 12, 180, 12, 0x0b1020);
    for (i = 0; i < 4; i++) {                   /* taskbar icons */
        int ix = (a->set.taskbar_left ? x0 + 6 : x0 + 90 - 17) + i * 9;
        omni_client_rfill(c, ix, y + 10 + 108 - 9, 6, 6, 2, i == 1 ? ac : 0xcbd5e1);
    }
    omni_client_textt(c, x0 + 204, y + 26, C_DIM, "Background");
    omni_client_text2(c, x0 + 204, y + 40, C_INK, omni_walls[a->set.wallpaper % omni_walls_n].name);
    omni_client_textt(c, x0 + 204, y + 74, C_DIM, "Accent color");
    omni_client_text2(c, x0 + 204, y + 88, C_INK, omni_accents[a->set.accent % omni_accents_n].name);
    y += 140;

    card(a, y, 46 + rows * (th + 30));
    omni_client_textt(c, x0, y + 16, C_INK, "Background");
    omni_client_textt(c, x0 + 88, y + 16, C_DIM, "Choose a picture for your desktop");
    for (i = 0; i < omni_walls_n; i++) {
        int tx = x0 + (i % 6) * (tw + 8), ty = y + 38 + (i / 6) * (th + 30);
        if (i == a->set.wallpaper)
            omni_client_rfill(c, tx - 3, ty - 3, tw + 6, th + 6, 6, ac);
        wall_thumb(a, tx, ty, tw, th, i);
        snprintf(s, sizeof(s), "%s", omni_walls[i].name);
        omni_client_textt_box(c, tx, ty + th + 8, tw, OMNI_ALIGN_CENTER,
                              i == a->set.wallpaper ? C_INK : C_DIM, s);
        add_zone(a, tx, ty, tw, th + 18, Z_WALL, i);
    }
    y += 46 + rows * (th + 30) + 12;

    card(a, y, 134);
    omni_client_textt(c, x0, y + 16, C_INK, "Accent color");
    omni_client_textt(c, x0 + 112, y + 16, C_DIM, "Used for highlights on the taskbar and Start");
    for (i = 0; i < omni_accents_n; i++) {
        int sx = x0 + 4 + i * 46, sy = y + 44;
        if (i == a->set.accent) {
            omni_client_rfill(c, sx - 5, sy - 5, 40, 40, 20, C_INK);
            omni_client_rfill(c, sx - 3, sy - 3, 36, 36, 18, C_CARD);
        }
        omni_client_rfill(c, sx, sy, 30, 30, 15, omni_accents[i].rgb);
        add_zone(a, sx - 4, sy - 4, 38, 38, Z_ACCENT, i);
    }
    /* glass: windows, Start and the taskbar show what is behind them */
    omni_client_fill(c, x0, y + 89, cw - 36, 1, C_BORDER);
    omni_client_textt(c, x0, y + 108, C_INK, "Transparency effects");
    omni_client_textt(c, x0 + 160, y + 108, C_DIM, "Glass windows, Start and taskbar");
    toggle(a, y + 101, a->set.transparency, T_TRANSP);
    y += 146;

    /* taskbar: icons centred (Windows 11) or on the left; desktop icons */
    card(a, y, 80);
    omni_client_textt(c, x0, y + 17, C_INK, "Taskbar alignment");
    for (i = 0; i < 2; i++) {                   /* [ Left ][ Center ] */
        static const char *const names[2] = { "Left", "Center" };
        int on = (i == 0) == (a->set.taskbar_left != 0), bx = x0 + cw - 36 - 168 + i * 84;
        omni_client_rfill(c, bx, y + 8, 84, 26, 5, on ? ac : C_BTN_BD);
        omni_client_rfill(c, bx + 1, y + 9, 82, 24, 4, on ? ac : C_BTN);
        omni_client_textt_box(c, bx, y + 17, 84, OMNI_ALIGN_CENTER,
                              on ? 0xffffff : C_INK, names[i]);
        add_zone(a, bx, y + 8, 84, 26, Z_ALIGN, i);
    }
    omni_client_fill(c, x0, y + 41, cw - 36, 1, C_BORDER);
    omni_client_textt(c, x0, y + 55, C_INK, "Desktop icons");
    omni_client_textt(c, x0 + 120, y + 55, C_DIM, "This PC, Browser, OmniOS Code, Terminal...");
    toggle(a, y + 48, a->set.desktop_icons, T_DESKICONS);
}

#define APPS_LIST_MAX (OMNI_CATALOG_MAX + 32)
#define APPS_PKG_MAX  32

struct apps_row {
    const char *name, *sub;
    uint32_t color;
    char glyph;
};

/* package info for the .omni rows (their names live in here) */
static struct {
    struct omni_pkg_info pkg;
} g_apps_pkg[APPS_PKG_MAX];

/* append the installed .omni packages: $HOME/Apps, then OmniOS's own */
static void apps_add_pkgs(struct apps_row *list, int *n)
{
    char dirs[2][512];
    int k, count = 0;

    omni_pkg_user_dir(dirs[0], sizeof(dirs[0]));
    snprintf(dirs[1], sizeof(dirs[1]), "%s", OMNI_PKG_SYS_DIR);
    for (k = 0; k < 2; k++) {
        DIR *d = opendir(dirs[k]);
        struct dirent *de;
        if (!d)
            continue;
        while ((de = readdir(d)) != NULL && count < APPS_PKG_MAX && *n < APPS_LIST_MAX) {
            size_t l = strlen(de->d_name);
            char path[600];
            struct omni_pkg_info *pk;
            int i, dup = 0;

            if (l < 6 || strcmp(de->d_name + l - 5, ".omni") != 0)
                continue;
            snprintf(path, sizeof(path), "%s/%s", dirs[k], de->d_name);
            pk = &g_apps_pkg[count].pkg;
            if (omni_pkg_read_info(path, pk) != 0)
                continue;
            for (i = 0; i < *n; i++)
                if (strcasecmp(list[i].name, pk->name) == 0) {
                    dup = 1;
                    break;
                }
            if (dup) {
                omni_pkg_free(pk);
                continue;
            }
            list[*n].name = pk->name;
            list[*n].sub = pk->category[0] ? pk->category : "OmniOS app";
            list[*n].color = pk->rgb ? pk->rgb : 0x6366f1;
            list[*n].glyph = pk->glyph ? pk->glyph
                                       : (pk->name[0] ? pk->name[0] : '?');
            omni_pkg_free(pk);              /* the list shows the glyph */
            (*n)++;
            count++;
        }
        closedir(d);
    }
}

static void page_apps(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    static struct apps_row list[APPS_LIST_MAX];
    unsigned char inst[OMNI_CATALOG_MAX];
    int y = 62, i, j, start, n = 0, shown = 0, rows, cw = card_w(a);
    char s[64];

    omni_apps_load(inst);
    for (i = 0; i < omni_catalog_n && n < APPS_LIST_MAX; i++) {
        const struct omni_app_info *ap = &omni_catalog[i];
        if (!inst[i])
            continue;
        list[n].name = ap->name;
        list[n].sub = ap->system ? "System app" : ap->category;
        list[n].color = ap->color;
        list[n].glyph = ap->glyph;
        n++;
    }
    start = n;
    apps_add_pkgs(list, &n);
    for (j = start + 1; j < n; j++) {       /* packages by name */
        struct apps_row t = list[j];
        i = j - 1;
        while (i >= start && strcasecmp(list[i].name, t.name) > 0) {
            list[i + 1] = list[i];
            i--;
        }
        list[i + 1] = t;
    }
    rows = (a->h - 62 - 104 - 64) / 34;
    if (rows > n)
        rows = n;
    card(a, y, 50 + rows * 34 + (n > rows ? 20 : 0));
    omni_client_textt(c, CARD_X + 18, y + 18, C_INK, "Installed apps");
    snprintf(s, sizeof(s), "%d apps", n);
    right_text(a, y + 18, C_DIM, s);
    omni_client_fill(c, CARD_X + 18, y + 40, cw - 36, 1, C_BORDER);
    for (i = 0; i < n && shown < rows; i++) {
        const struct apps_row *row = &list[i];
        int ry = y + 46 + shown * 34;
        omni_client_icon(c, CARD_X + 18, ry + 5, 24, row->color, row->glyph);
        omni_client_textt(c, CARD_X + 54, ry + 13, C_INK, row->name);
        right_text(a, ry + 13, C_DIM, row->sub);
        shown++;
    }
    if (n > rows) {
        snprintf(s, sizeof(s), "and %d more", n - rows);
        omni_client_textt(c, CARD_X + 54, y + 46 + rows * 34 + 4, C_DIM, s);
    }
    y += 50 + rows * 34 + (n > rows ? 20 : 0) + 12;
    row_card(a, y, 64, "Get more apps", "Games and tools from the App Store");
    button(a, CARD_X + cw - 18 - 150, y + 17, 150, "Open App Store", 1, B_STORE);
}

static void field(struct app *a, int y, const char *label, int idx)
{
    struct omni_client_conn *c = &a->c;
    int x = CARD_X + 200, w = 220, n = (int)strlen(a->pw[idx]), i;
    char stars[64];
    omni_client_textt(c, CARD_X + 18, y + 11, C_INK, label);
    omni_client_rfill(c, x, y, w, 30, 5, a->pw_field == idx ? accent(a) : C_BTN_BD);
    omni_client_rfill(c, x + 1, y + 1, w - 2, 28, 4, C_CARD);
    for (i = 0; i < n && i < 24; i++)
        stars[i] = '*';
    stars[i] = '\0';
    omni_client_textt(c, x + 10, y + 11, C_INK, stars);
    if (a->pw_field == idx)
        omni_client_fill(c, x + 10 + i * 8 + 1, y + 8, 2, 14, C_INK);   /* caret */
    add_zone(a, x, y, w, 30, Z_FIELD, idx);
}

static void page_accounts(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    int y = 62, cw = card_w(a), has = omni_account_has_password();
    char s[128];

    card(a, y, 100);
    omni_client_icon(c, CARD_X + 18, y + 18, 64, accent(a), 'u');
    omni_client_text2(c, CARD_X + 100, y + 30, C_INK, omni_account_display());
    snprintf(s, sizeof(s), "%s  -  Administrator  -  Local account", omni_account_login());
    omni_client_textt(c, CARD_X + 100, y + 58, C_DIM, s);
    y += 112;

    if (!a->pw_open) {
        row_card(a, y, 64, "Password", a->pw_msg[0] ? " " :
                 (has ? "Your account is protected with a password"
                      : "No password: anyone can sign in"));
        if (a->pw_msg[0])
            omni_client_textt(c, CARD_X + 18, y + 37, a->pw_ok ? C_OK : C_ERR, a->pw_msg);
        button(a, CARD_X + cw - 18 - 110, y + 17, 110, has ? "Change" : "Add", 0, B_PW_OPEN);
        y += 76;
    } else {
        int fy = y + 48, h = 48 + (has ? 3 : 2) * 40 + 88;
        card(a, y, h);
        omni_client_textt(c, CARD_X + 18, y + 18, C_INK, has ? "Change your password" : "Add a password");
        omni_client_textt(c, CARD_X + 250, y + 18, C_DIM, "Leave both new fields empty to remove it");
        if (has) {
            field(a, fy, "Current password", 0);
            fy += 40;
        }
        field(a, fy, "New password", 1);
        fy += 40;
        field(a, fy, "Confirm password", 2);
        fy += 48;
        button(a, CARD_X + 200, fy, 104, "Save", 1, B_PW_SAVE);
        button(a, CARD_X + 316, fy, 104, "Cancel", 0, B_PW_CANCEL);
        if (a->pw_msg[0])
            omni_client_textt(c, CARD_X + 200, fy + 42, a->pw_ok ? C_OK : C_ERR, a->pw_msg);
        y += h + 12;
    }

    row_card(a, y, 64, "Sign-in screen", "Show the sign-in screen when OmniOS starts");
    toggle(a, y + 21, a->set.signin, T_SIGNIN);
    y += 76;
    row_card(a, y, 64, "Lock automatically",
             "Lock the screen after 5 minutes without activity");
    toggle(a, y + 21, a->set.idle_lock, T_IDLELOCK);
    y += 76;
    row_card(a, y, 64, "Lock your screen", "Press Windows + L at any time");
}

/* Notifications: update banners and the taskbar's update tray icon */
static void page_notify(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    int y = 62, cw = card_w(a), x0 = CARD_X + 18, on = a->set.notifications;
    int pw = cw - 36, px = x0, py = y + 42, ph = 112;

    card(a, y, 184);
    omni_client_textt(c, x0, y + 16, C_INK, "Update notifications");
    omni_client_textt(c, x0 + 152, y + 16, C_DIM,
                      on ? "Notification banners are on" : "Notification banners are off");
    /* a preview of the banner the desktop shows above the taskbar */
    omni_client_rfill(c, px, py, pw, ph, 10, on ? 0x1e293b : 0xcbd5e1);
    if (on) {
        int bw = 110, bh = 26, lx = px + pw - 14 - bw;
        int by = py + ph - 12 - bh;
        omni_client_rfill(c, px + 1, py + 1, pw - 2, ph - 2, 9, 0x111827);
        omni_client_rfill(c, px + 1, py + 1, pw - 2, 1, 0, 0x1f2937);
        omni_client_icon(c, px + 16, py + 12, 24, 0, 'U');
        omni_client_textt(c, px + 48, py + 12, 0xf3f5f9, "OmniOS Update");
        omni_client_textt(c, px + 48, py + 34, 0x9ca3af, "An update is available");
        omni_client_textt(c, px + 48, py + 52, 0x6b7280,
                          "Download it now or install it after you restart.");
        omni_client_rfill(c, px + 14, by, bw, bh, 6, 0x3b82f6);
        omni_client_textt_box(c, px + 14, by + 9, bw, OMNI_ALIGN_CENTER, 0xffffff, "Download");
        omni_client_rfill(c, lx, by, bw, bh, 6, 0x334155);
        omni_client_textt_box(c, lx, by + 9, bw, OMNI_ALIGN_CENTER, 0xf3f5f9, "Later");
        omni_client_textt(c, px + 12, py + ph - 4 - 8, 0x6b7280, "Preview");
    } else {
        omni_client_textt_box(c, px + 1, py + 42, pw - 2, OMNI_ALIGN_CENTER, 0x475569,
                              "No banner");
        omni_client_textt_box(c, px + 1, py + 64, pw - 2, OMNI_ALIGN_CENTER, 0x64748b,
                              "You won't be interrupted when an update is ready.");
    }
    y += 196;

    row_card(a, y, 64, "Show update banners",
             "Pop up a notification when an update is available or ready");
    toggle(a, y + 21, a->set.notifications, T_NOTIF);
    y += 76;
    row_card(a, y, 64, "Show update icon in the taskbar",
             "Keep the update tray icon visible while an update is waiting");
    toggle(a, y + 21, a->set.tray_update, T_TRAYUPD);
    y += 76;

    omni_client_textt(c, CARD_X + 4, y, C_DIM,
                      "Banners slide in above the taskbar in the bottom-right corner and");
    omni_client_textt(c, CARD_X + 4, y + 16, C_DIM,
                      "fade after 12 seconds unless you point at them. With the tray icon");
    omni_client_textt(c, CARD_X + 4, y + 32, C_DIM,
                      "off, update news still appears in Quick Settings and OmniOS Update.");
}

static void page_time(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    time_t t = time(NULL);
    struct tm tmv;
    char s[96];
    int y = 62, cw = card_w(a), bx;

    localtime_r(&t, &tmv);
    card(a, y, 96);
    if (a->set.clock24) {
        if (a->set.clock_seconds)
            strftime(s, sizeof(s), "%H:%M:%S", &tmv);
        else
            strftime(s, sizeof(s), "%H:%M", &tmv);
    } else {
        int hr = tmv.tm_hour % 12;
        if (a->set.clock_seconds)
            snprintf(s, sizeof(s), "%d:%02d:%02d %s", hr ? hr : 12, tmv.tm_min,
                     tmv.tm_sec, tmv.tm_hour < 12 ? "AM" : "PM");
        else
            snprintf(s, sizeof(s), "%d:%02d %s", hr ? hr : 12, tmv.tm_min,
                     tmv.tm_hour < 12 ? "AM" : "PM");
    }
    omni_client_text2(c, CARD_X + 18, y + 20, C_INK, s);
    strftime(s, sizeof(s), "%A, %B %d, %Y", &tmv);
    omni_client_textt(c, CARD_X + 18, y + 50, C_INK, s);
    omni_client_textt(c, CARD_X + 18, y + 68, C_DIM, omni_zones[a->set.zone % omni_zones_n].name);
    y += 108;

    row_card(a, y, 64, "Time zone", NULL);
    bx = CARD_X + cw - 18 - 34 - 272 - 34 - 8;
    button(a, bx, y + 17, 34, "<", 0, 0);
    a->z[a->nz - 1].kind = Z_ZPREV;
    omni_client_rfill(c, bx + 38, y + 17, 272, BTN_H, 5, C_BTN_BD);
    omni_client_rfill(c, bx + 39, y + 18, 270, BTN_H - 2, 4, C_CARD);
    snprintf(s, sizeof(s), "%.32s", omni_zones[a->set.zone % omni_zones_n].name);
    omni_client_textt_box(c, bx + 42, y + 28, 264, OMNI_ALIGN_CENTER, C_INK, s);
    button(a, bx + 38 + 272 + 4, y + 17, 34, ">", 0, 0);
    a->z[a->nz - 1].kind = Z_ZNEXT;
    y += 76;

    row_card(a, y, 64, "24-hour clock", "Show the time as 17:30 instead of 5:30 PM");
    toggle(a, y + 21, a->set.clock24, T_CLOCK24);
    y += 76;
    row_card(a, y, 64, "Show seconds in the taskbar clock",
             "Tick every second in the taskbar and here");
    toggle(a, y + 21, a->set.clock_seconds, T_CLOCKSEC);
    y += 76;
    row_card(a, y, 64, "Show date in the taskbar",
             "Show today's date beneath the time");
    toggle(a, y + 21, a->set.taskbar_date, T_TASKDATE);
    y += 76;
    row_card(a, y, 52, "Language", NULL);
    right_text(a, y + 22, C_INK, "English (United States)");
    y += 60;
    row_card(a, y, 52, "Keyboard layout", NULL);
    right_text(a, y + 22, C_INK, "US");
}

static void when_text(long t, char *out, size_t n)
{
    time_t now = time(NULL), tt = (time_t)t;
    struct tm a, b;
    int hr;
    localtime_r(&now, &a);
    localtime_r(&tt, &b);
    hr = b.tm_hour % 12;
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday)
        snprintf(out, n, "Today, %d:%02d %s", hr ? hr : 12, b.tm_min, b.tm_hour < 12 ? "AM" : "PM");
    else
        strftime(out, n, "%b %d, %Y", &b);
}

/* "Oct 1, 2026" */
static void date_text(long t, char *out, size_t n)
{
    time_t tt = (time_t)t;
    struct tm tmv;
    char mon[16];
    localtime_r(&tt, &tmv);
    strftime(mon, sizeof(mon), "%b", &tmv);
    snprintf(out, n, "%s %d, %d", mon, tmv.tm_mday, tmv.tm_year + 1900);
}

static void page_update(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    const struct omni_update_status *us = &a->us;
    const char *title, *btn = NULL;
    char sub[160], s[160], line[128];
    int y = 62, cw = card_w(a), act = B_UPD_CHECK, n = 0;
    int paused = omni_updates_paused(&a->set);
    FILE *f;

    sub[0] = '\0';
    switch (paused && us->state != UPD_READY && us->state != UPD_DOWNLOADING ? -1 : us->state) {
    case -1:                    /* like Windows: paused, with a way back */
        title = "Updates paused";
        date_text(a->set.pause_until, s, sizeof(s));
        snprintf(sub, sizeof(sub), "Updates will resume on %s", s);
        btn = "Resume updates";
        act = B_UPD_RESUME;
        break;
    case UPD_CHECKING:
        title = "Checking for updates...";
        snprintf(sub, sizeof(sub), "Looking for a newer OmniOS on GitHub");
        break;
    case UPD_UPTODATE:
        title = "You're up to date";
        when_text(us->checked, s, sizeof(s));
        snprintf(sub, sizeof(sub), "Last checked: %s", s);
        btn = "Check for updates";
        break;
    case UPD_AVAILABLE:
        title = "Update available";
        snprintf(sub, sizeof(sub), "OmniOS %s is ready to download", us->latest);
        btn = "Download & install";
        act = B_UPD_INSTALL;
        break;
    case UPD_DOWNLOADING:
        title = "Downloading update";
        snprintf(sub, sizeof(sub), "OmniOS %s  -  %d%%", us->latest, us->progress);
        break;
    case UPD_READY:
        title = "Restart required";
        snprintf(sub, sizeof(sub), "Restart to finish installing OmniOS %s.", us->latest);
        btn = "Restart now";
        act = B_UPD_RESTART;
        break;
    case UPD_ERROR:
        title = "Couldn't update";
        snprintf(sub, sizeof(sub), "%.150s", us->message[0] ? us->message : "Something went wrong.");
        btn = "Try again";
        break;
    default:
        title = "OmniOS Update";
        snprintf(sub, sizeof(sub), "OmniOS looks for updates when it's connected to the internet");
        btn = "Check for updates";
        break;
    }
    card(a, y, 110);
    omni_client_icon(c, CARD_X + 18, y + 26, 56, 0x3b82f6, 'U');
    omni_client_text2(c, CARD_X + 92, y + 30, C_INK, title);
    {                           /* one or two lines under the title */
        int maxc = (cw - 92 - 18) / 8, cut = (int)strlen(sub);
        if (maxc > 20 && cut > maxc) {
            for (cut = maxc; cut > 0 && sub[cut] != ' '; cut--)
                ;
            if (cut == 0)
                cut = maxc;
            snprintf(s, sizeof(s), "%.*s", cut, sub);
            omni_client_textt(c, CARD_X + 92, y + 58, C_DIM, s);
            snprintf(s, sizeof(s), "%.*s", maxc, sub + cut + (sub[cut] == ' '));
            omni_client_textt(c, CARD_X + 92, y + 74, C_DIM, s);
        } else {
            omni_client_textt(c, CARD_X + 92, y + 58, C_DIM, sub);
        }
    }
    if (us->state == UPD_DOWNLOADING) {
        int bw = cw - 92 - 36, p = us->progress < 0 ? 0 : (us->progress > 100 ? 100 : us->progress);
        omni_client_rfill(c, CARD_X + 92, y + 78, bw, 6, 3, C_SEL);
        if (p)
            omni_client_rfill(c, CARD_X + 92, y + 78, bw * p / 100 < 6 ? 6 : bw * p / 100, 6, 3, accent(a));
    }
    if (btn)
        button(a, CARD_X + cw - 18 - 160, y + 22, 160, btn, 1, act);
    y += 122;

    if (paused) {
        date_text(a->set.pause_until, s, sizeof(s));
        snprintf(line, sizeof(line), "Paused until %s", s);
    }
    row_card(a, y, 64, "Pause updates", paused ? line : "Take a break from automatic updates");
    if (!paused || a->set.pause_until + OMNI_PAUSE_STEP <= (long)time(NULL) + OMNI_PAUSE_MAX)
        button(a, CARD_X + cw - 18 - 160, y + 17, 160,
               paused ? "Pause 1 more week" : "Pause for 1 week", 0, B_UPD_PAUSE);
    y += 76;

    row_card(a, y, 64, "Get updates automatically",
             "Download new versions in the background");
    toggle(a, y + 21, a->set.autoupdate, T_AUTOUPD);
    y += 76;

    card(a, y, 112);
    omni_client_textt(c, CARD_X + 18, y + 16, C_INK, "Update history");
    snprintf(s, sizeof(s), "%s/history", omni_update_dir());
    if ((f = fopen(s, "r"))) {
        char last[4][128];
        int k, total = 0;
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = '\0';
            snprintf(last[total % 4], sizeof(last[0]), "%s", line);
            total++;
        }
        fclose(f);
        n = total < 4 ? total : 4;
        for (k = 0; k < n; k++)                 /* newest first */
            omni_client_textt(c, CARD_X + 18, y + 38 + k * 17, C_DIM,
                              last[(total - 1 - k) % 4]);
    }
    if (n == 0)
        omni_client_textt(c, CARD_X + 18, y + 38, C_DIM, "No updates yet.");
    y += 124;
    snprintf(s, sizeof(s), "Current version: OmniOS %s",
             us->current[0] ? us->current : "(development build)");
    omni_client_textt(c, CARD_X + 4, y, C_INK, s);
    omni_client_textt(c, CARD_X + 4, y + 16, C_DIM,
                      "Updates come from github.com/OmniNodeCo/OmniOS and are checked");
    omni_client_textt(c, CARD_X + 4, y + 30, C_DIM,
                      "against the SHA-256 checksum published with each release.");
    omni_client_textt(c, CARD_X + 4, y + 44, C_DIM,
                      "OmniOS Defender's definitions update from there every day too.");
}

/* ------------------------------------------------------------------ */
/* Reset: delete a disk and reinstall OmniOS                          */
/* ------------------------------------------------------------------ */

struct reset_disk {
    char dev[64];
    char model[96];
    unsigned long long bytes;
};

static int reset_read_text(const char *path, char *out, size_t n)
{
    FILE *f = fopen(path, "r");

    out[0] = '\0';
    if (!f)
        return -1;
    if (!fgets(out, (int)n, f)) {
        fclose(f);
        out[0] = '\0';
        return -1;
    }
    fclose(f);
    out[strcspn(out, "\r\n")] = '\0';
    return 0;
}

/* is this device (or one of its partitions) a live-ISO disk? */
static int reset_is_iso_dev(const char *dev)
{
    char buf[2048];
    int fd;
    ssize_t r;

    fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    r = pread(fd, buf, sizeof(buf), 16 * 2048);
    close(fd);
    return r == (ssize_t)sizeof(buf) && memcmp(buf + 1, "CD001", 5) == 0 &&
           memcmp(buf + 40, "OMNIOS", 6) == 0;
}

static int reset_is_live_iso(const char *name)
{
    char dev[160], path[256];
    DIR *d;
    struct dirent *de;

    snprintf(dev, sizeof(dev), "/dev/%s", name);
    if (reset_is_iso_dev(dev))
        return 1;
    snprintf(path, sizeof(path), "/sys/block/%s", name);
    d = opendir(path);
    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, name, strlen(name)) != 0 ||
            de->d_name[0] == '.')
            continue;
        snprintf(dev, sizeof(dev), "/dev/%s", de->d_name);
        if (reset_is_iso_dev(dev)) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

/* list installable disks, skipping the live ISO so it can't be wiped */
static int reset_disk_list(struct reset_disk *out, int max)
{
    DIR *d = opendir("/sys/block");
    struct dirent *de;
    int n = 0;

    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL && n < max) {
        const char *name = de->d_name;
        char path[256], buf[128];
        unsigned long long size;

        if (name[0] == '.' || strncmp(name, "loop", 4) == 0 ||
            strncmp(name, "ram", 3) == 0 || strncmp(name, "sr", 2) == 0 ||
            strncmp(name, "zram", 4) == 0 || strncmp(name, "dm-", 3) == 0 ||
            strncmp(name, "md", 2) == 0 || strncmp(name, "nbd", 3) == 0)
            continue;
        if (reset_is_live_iso(name))
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/removable", name);
        if (reset_read_text(path, buf, sizeof(buf)) == 0 && buf[0] == '1')
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/size", name);
        if (reset_read_text(path, buf, sizeof(buf)) != 0)
            continue;
        size = strtoull(buf, NULL, 10);
        if (size < 256 * 1024)              /* at least 128 MB */
            continue;
        snprintf(out[n].dev, sizeof(out[n].dev), "/dev/%s", name);
        out[n].bytes = size * 512ULL;
        snprintf(path, sizeof(path), "/sys/block/%s/device/model", name);
        if (reset_read_text(path, out[n].model, sizeof(out[n].model)) != 0)
            snprintf(out[n].model, sizeof(out[n].model), "Disk");
        n++;
    }
    closedir(d);
    return n;
}

/* copy the tail of the installer's log into reset_lines */
static void reset_read_tail(struct app *a)
{
    FILE *f = fopen("/tmp/omnios-reset.log", "r");
    char buf[2048], *p, *nl;
    size_t n = 0, r, start;
    int line = 0;

    a->reset_nlines = 0;
    if (!f) {
        snprintf(a->reset_lines[0], sizeof(a->reset_lines[0]),
                 "no installer log (expected /tmp/omnios-reset.log)");
        a->reset_nlines = 1;
        return;
    }
    while (n < sizeof(buf) - 1 && (r = fread(buf + n, 1, sizeof(buf) - 1 - n, f)) > 0)
        n += r;
    fclose(f);
    buf[n] = '\0';
    if (n == 0) {
        snprintf(a->reset_lines[0], sizeof(a->reset_lines[0]),
                 "the installer wrote no output");
        a->reset_nlines = 1;
        return;
    }
    start = n > 1200 ? n - 1200 : 0;
    memmove(buf, buf + start, n - start);
    buf[n - start] = '\0';
    p = buf;
    for (;;) {
        size_t len;

        nl = strchr(p, '\n');
        len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(a->reset_lines[0]))
            len = sizeof(a->reset_lines[0]) - 1;
        if (line < 6) {
            memcpy(a->reset_lines[line], p, len);
            a->reset_lines[line][len] = '\0';
            a->reset_nlines++;
        }
        line++;
        if (!nl)
            break;
        p = nl + 1;
    }
    if (a->reset_nlines == 0) {
        snprintf(a->reset_lines[0], sizeof(a->reset_lines[0]),
                 "the installer wrote no output");
        a->reset_nlines = 1;
    }
}

static void reset_reap(struct app *a)
{
    int st;
    pid_t r;

    if (!a->reset_running || a->reset_pid <= 0)
        return;
    r = waitpid(a->reset_pid, &st, WNOHANG);
    if (r <= 0)
        return;
    a->reset_pid = -1;
    a->reset_running = 0;
    a->reset_rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (a->reset_rc == 0) {
        a->reset_ok = 1;
        snprintf(a->reset_status, sizeof(a->reset_status),
                 "Install finished. Restart to boot OmniOS.");
    } else {
        a->reset_ok = 0;
        reset_read_tail(a);
        snprintf(a->reset_status, sizeof(a->reset_status),
                 "Reinstall failed (exit %d).", a->reset_rc);
    }
}

static void reset_start(struct app *a)
{
    struct reset_disk disks[16];
    int n = reset_disk_list(disks, 16);
    char dev[64], log[64];
    pid_t pid;

    if (a->reset_disk < 0 || a->reset_disk >= n)
        return;
    snprintf(dev, sizeof(dev), "%s", disks[a->reset_disk].dev);
    snprintf(log, sizeof(log), "/tmp/omnios-reset.log");
    pid = fork();
    if (pid < 0)
        return;
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);

        setsid();
        signal(SIGCHLD, SIG_DFL);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        execl("/usr/bin/omnios-install", "omnios-install", "--auto",
              "--reboot", dev, (char *)NULL);
        _exit(127);
    }
    a->reset_pid = pid;
    a->reset_running = 1;
    a->reset_ok = 0;
    a->reset_rc = -1;
    a->reset_t0 = (long long)time(NULL);
    a->reset_nlines = 0;
    a->reset_type[0] = '\0';
    a->reset_confirm = 0;
    a->reset_status[0] = '\0';
}

static void page_reset(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    struct reset_disk disks[5];
    int n = reset_disk_list(disks, 5);
    int y = 62, cw = card_w(a), rows, i;
    char s[160];

    if (a->reset_disk < 0 || a->reset_disk >= n)
        a->reset_disk = n > 0 ? 0 : -1;
    rows = n > 5 ? 5 : n;
    if (a->reset_disk >= rows)
        a->reset_disk = rows > 0 ? rows - 1 : -1;

    /* what this does, in the plainest possible terms */
    card(a, y, 104);
    omni_client_icon(c, CARD_X + 18, y + 16, 48, 0xdc2626, '!');
    omni_client_text2(c, CARD_X + 84, y + 18, C_INK, "Delete disk and reinstall");
    omni_client_textt(c, CARD_X + 84, y + 52, C_ERR,
                     "This factory reset wipes the whole disk and every file on it.");
    omni_client_textt(c, CARD_X + 84, y + 70, C_DIM,
                     "Other operating systems are erased too, and OmniOS is then");
    omni_client_textt(c, CARD_X + 84, y + 88, C_DIM,
                     "installed from this live image. This cannot be undone.");
    y += 114;

    /* the disk list; the live ISO is never offered */
    card(a, y, 34 + rows * 40);
    omni_client_textt(c, CARD_X + 18, y + 10, C_INK, "Disk to erase");
    if (n == 0) {
        omni_client_textt(c, CARD_X + 18, y + 40, C_DIM,
                          "No disk was found. Connect a disk and try again.");
    } else {
        for (i = 0; i < rows; i++) {
            int ry = y + 38 + i * 40;
            int sel = i == a->reset_disk;

            omni_client_rfill(c, CARD_X + 12, ry, cw - 24, 36, 6,
                              sel ? 0xfef2f2 : C_CARD);
            omni_client_rfill(c, CARD_X + 12, ry, cw - 24, 36, 6,
                              sel ? 0xfecaca : 0xe2e5ea);
            omni_client_rfill(c, CARD_X + 13, ry + 1, cw - 26, 34, 5,
                              sel ? 0xfef2f2 : C_CARD);
            omni_client_icon(c, CARD_X + 24, ry + 8, 20, 0x64748b, 'd');
            omni_client_textt(c, CARD_X + 54, ry + 6, C_INK, disks[i].dev);
            snprintf(s, sizeof(s), "%.60s  -  %llu GB", disks[i].model,
                     disks[i].bytes / 1000000000ULL);
            omni_client_textt(c, CARD_X + 54, ry + 22, C_DIM, s);
            add_zone(a, CARD_X + 12, ry, cw - 24, 36, Z_DISK, i);
        }
        if (n > 5) {
            snprintf(s, sizeof(s), "showing %d of %d", rows, n);
            omni_client_textt_box(c, CARD_X + cw - 18 - 170, y + 10, 170,
                                  OMNI_ALIGN_RIGHT, C_DIM, s);
        }
    }
    y += 34 + rows * 40 + 12;

    if (a->reset_running) {
        int el = (int)(time(NULL) - a->reset_t0);
        int bar = (el % 40) * (cw - 40) / 40;

        if (bar < 8)
            bar = 8;
        if (bar > cw - 40)
            bar = cw - 40;
        card(a, y, 150);
        omni_client_icon(c, CARD_X + 18, y + 18, 56, 0x2563eb, '.');
        omni_client_text2(c, CARD_X + 92, y + 22, C_INK, "Reinstall OmniOS");
        omni_client_textt(c, CARD_X + 92, y + 58, C_DIM,
                         "Erasing the disk and writing the system.");
        omni_client_textt(c, CARD_X + 92, y + 80, C_INK,
                         "Do not turn off the power or restart the computer.");
        if (a->reset_disk >= 0 && a->reset_disk < rows)
            omni_client_textt(c, CARD_X + 92, y + 100, C_DIM, disks[a->reset_disk].dev);
        omni_client_rfill(c, CARD_X + 20, y + 120, cw - 40, 12, 6, 0xe2e8f0);
        omni_client_rfill(c, CARD_X + 20, y + 120, bar, 12, 6, 0x2563eb);
        snprintf(s, sizeof(s), "Installing... %d s elapsed", el);
        omni_client_textt(c, CARD_X + 20, y + 138, C_DIM, s);
        y += 162;
    } else if (a->reset_rc >= 0) {
        int ok = a->reset_ok;

        card(a, y, ok ? 150 : 220);
        omni_client_icon(c, CARD_X + 18, y + 18, 56, ok ? 0x15803d : 0xdc2626,
                         ok ? '+' : '!');
        omni_client_text2(c, CARD_X + 92, y + 20, C_INK,
                         ok ? "Reinstall finished" : "Reinstall failed");
        if (ok) {
            omni_client_textt(c, CARD_X + 92, y + 62, C_DIM,
                             "OmniOS was written to the disk. Restart to boot it.");
            button(a, CARD_X + 92, y + 96, 190, "Restart now", 1, B_RESET_REBOOT);
        } else {
            int show;

            omni_client_textt(c, CARD_X + 92, y + 50, C_ERR, a->reset_status);
            show = a->reset_nlines < 4 ? a->reset_nlines : 4;
            for (i = 0; i < show; i++)
                omni_client_textt(c, CARD_X + 92, y + 74 + i * 18, C_DIM,
                                 a->reset_lines[i]);
            button(a, CARD_X + 92, y + 158, 190, "Try again", 1, B_RESET_ERASE);
        }
        y += ok ? 162 : 232;
    } else if (a->reset_confirm) {
        card(a, y, 200);
        omni_client_icon(c, CARD_X + 18, y + 16, 48, 0xdc2626, '!');
        omni_client_text2(c, CARD_X + 84, y + 18, C_ERR, "Type ERASE to confirm");
        omni_client_textt(c, CARD_X + 84, y + 54, C_DIM,
                         "This erases the disk for real. There is no undo.");
        omni_client_rfill(c, CARD_X + 84, y + 80, 420, 36, 6,
                          a->reset_type[0] ? 0xffffff : 0xf1f5f9);
        omni_client_textt(c, CARD_X + 96, y + 90, C_INK,
                         a->reset_type[0] ? a->reset_type : "ERASE");
        button(a, CARD_X + 18, y + 136, 150, "Cancel", 0, B_RESET_CANCEL);
        button(a, CARD_X + 176, y + 136, 280, "Erase disk and reinstall",
               strcmp(a->reset_type, "ERASE") == 0, B_RESET_ERASE);
        omni_client_textt(c, CARD_X + 84, y + 178, C_ERR,
                         "Type ERASE in all capitals, then choose Erase disk and reinstall.");
        y += 212;
    } else {
        button(a, CARD_X + 18, y + 4, 360, "Delete disk and reinstall", 1,
               B_RESET_ERASE);
        omni_client_textt(c, CARD_X + 392, y + 16, C_DIM,
                         "This erases the whole disk, not just settings.");
        y += 60;
    }
}

/* ------------------------------------------------------------------ */
/* drawing                                                            */
/* ------------------------------------------------------------------ */

static void draw_nav(struct app *a)
{
    struct omni_client_conn *c = &a->c;
    int i;
    omni_client_fill(c, 0, 0, NAV_W, a->h, C_NAV);
    omni_client_icon(c, 16, 18, 48, accent(a), 'u');
    omni_client_textt(c, 74, 28, C_INK, omni_account_display());
    omni_client_textt(c, 74, 44, C_DIM, "Local account");
    for (i = 0; i < PG_COUNT; i++) {
        int y = 90 + i * 40;
        if (i == a->page) {
            omni_client_rfill(c, 8, y, NAV_W - 16, 34, 6, C_SEL);
            omni_client_rfill(c, 8, y + 9, 3, 16, 2, accent(a));
        }
        omni_client_icon(c, 22, y + 7, 20, 0, g_pages[i].icon);
        omni_client_textt(c, 54, y + 13, C_INK, g_pages[i].name);
        add_zone(a, 8, y, NAV_W - 16, 34, Z_NAV, i);
    }
}

static void draw(struct app *a)
{
    a->nz = 0;
    omni_settings_load(&a->set);    /* Quick Settings may have changed it */
    draw_nav(a);
    omni_client_fill(&a->c, NAV_W, 0, a->w - NAV_W, a->h, C_BG);
    omni_client_text2(&a->c, CARD_X, 24, C_INK, g_pages[a->page].name);
    switch (a->page) {
    case PG_SYSTEM:   page_system(a); break;
    case PG_NETWORK:  page_network(a); break;
    case PG_PERSONAL: page_personal(a); break;
    case PG_APPS:     page_apps(a); break;
    case PG_ACCOUNTS: page_accounts(a); break;
    case PG_TIME:     page_time(a); break;
    case PG_NOTIFY:   page_notify(a); break;
    case PG_UPDATE:   page_update(a); break;
    case PG_RESET:    page_reset(a); break;
    default: break;
    }
    if (a->focus >= a->nz)
        a->focus = -1;
    focus_ring(a);
}

/* ------------------------------------------------------------------ */
/* actions                                                            */
/* ------------------------------------------------------------------ */

static void spawn(const char *path, const char *arg)
{
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        signal(SIGCHLD, SIG_DFL);
        setsid();
        if (fd >= 0) {
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        execl(path, path, arg, (char *)NULL);
        _exit(127);
    }
}

static const char *updater(void)
{
    const char *p = getenv("OMNI_UPDATER");
    return (p && *p) ? p : "/usr/bin/omnios-update";
}

static void save(struct app *a)
{
    omni_settings_save(&a->set);
}

static void set_page(struct app *a, int p)
{
    a->page = (p + PG_COUNT) % PG_COUNT;
    a->focus = -1;
    a->pw_msg[0] = '\0';
    if (a->page == PG_UPDATE)
        omni_update_read(&a->us);
}

static void pw_save(struct app *a)
{
    int has = omni_account_has_password();
    a->pw_ok = 0;
    if (has && !omni_account_check(a->pw[0])) {
        snprintf(a->pw_msg, sizeof(a->pw_msg), "The current password is incorrect.");
        a->pw_field = 0;
        return;
    }
    if (strcmp(a->pw[1], a->pw[2]) != 0) {
        snprintf(a->pw_msg, sizeof(a->pw_msg), "The new passwords don't match.");
        a->pw_field = 2;
        return;
    }
    if (omni_account_set_password(a->pw[1]) != 0) {
        snprintf(a->pw_msg, sizeof(a->pw_msg), "Couldn't save the password.");
        return;
    }
    a->pw_ok = 1;
    snprintf(a->pw_msg, sizeof(a->pw_msg), a->pw[1][0] ? "Password saved." : "Password removed.");
    memset(a->pw, 0, sizeof(a->pw));
    a->pw_open = 0;
}

static void activate(struct app *a, const struct zone *z, int dir)
{
    if (z->kind != Z_NAV && z->kind != Z_FIELD)
        omni_settings_load(&a->set);    /* change today's settings, not a stale copy */
    switch (z->kind) {
    case Z_NAV:
        set_page(a, z->arg);
        break;
    case Z_WALL:
        a->set.wallpaper = dir ? (a->set.wallpaper + dir + omni_walls_n) % omni_walls_n : z->arg;
        save(a);
        break;
    case Z_ACCENT:
        a->set.accent = dir ? (a->set.accent + dir + omni_accents_n) % omni_accents_n : z->arg;
        save(a);
        break;
    case Z_TOGGLE:
        if (z->arg == T_CLOCK24)   a->set.clock24 = !a->set.clock24;
        if (z->arg == T_AUTOUPD)   a->set.autoupdate = !a->set.autoupdate;
        if (z->arg == T_SIGNIN)    a->set.signin = !a->set.signin;
        if (z->arg == T_DESKICONS) a->set.desktop_icons = !a->set.desktop_icons;
        if (z->arg == T_TRANSP)    a->set.transparency = !a->set.transparency;
        if (z->arg == T_CLOCKSEC)  a->set.clock_seconds = !a->set.clock_seconds;
        if (z->arg == T_TASKDATE)  a->set.taskbar_date = !a->set.taskbar_date;
        if (z->arg == T_NOTIF)     a->set.notifications = !a->set.notifications;
        if (z->arg == T_TRAYUPD)   a->set.tray_update = !a->set.tray_update;
        if (z->arg == T_IDLELOCK)  a->set.idle_lock = !a->set.idle_lock;
        save(a);
        break;
    case Z_ALIGN:
        a->set.taskbar_left = dir ? (dir < 0) : (z->arg == 0);
        save(a);
        break;
    case Z_DISK:
        a->reset_disk = z->arg;
        a->reset_status[0] = '\0';
        break;
    case Z_ZPREV: case Z_ZNEXT:
        a->set.zone = (a->set.zone + (dir ? dir : (z->kind == Z_ZNEXT ? 1 : -1)) +
                       omni_zones_n) % omni_zones_n;
        save(a);
        omni_settings_apply_tz(&a->set);
        break;
    case Z_FIELD:
        a->pw_field = z->arg;
        break;
    case Z_BUTTON:
        switch (z->arg) {
        case B_STORE:      spawn("/usr/bin/omnios-store", NULL); break;
        case B_PW_OPEN:
            a->pw_open = 1;
            a->pw_msg[0] = '\0';
            memset(a->pw, 0, sizeof(a->pw));
            a->pw_field = omni_account_has_password() ? 0 : 1;
            a->focus = -1;
            break;
        case B_PW_SAVE:    pw_save(a); break;
        case B_PW_CANCEL:
            a->pw_open = 0;
            a->pw_msg[0] = '\0';
            memset(a->pw, 0, sizeof(a->pw));
            a->focus = -1;
            break;
        case B_UPD_CHECK:
            spawn(updater(), "check");
            a->us.state = UPD_CHECKING;
            break;
        case B_UPD_INSTALL:
            spawn(updater(), "install");
            a->us.state = UPD_DOWNLOADING;
            a->us.progress = 0;
            break;
        case B_UPD_RESTART:
            sync();
            kill(1, SIGQUIT);                   /* init restarts into the update */
            break;
        case B_UPD_PAUSE: {                     /* a week at a time, 5 at most */
            long now = (long)time(NULL);
            long from = a->set.pause_until > now ? a->set.pause_until : now;
            a->set.pause_until = from + OMNI_PAUSE_STEP;
            if (a->set.pause_until > now + OMNI_PAUSE_MAX)
                a->set.pause_until = now + OMNI_PAUSE_MAX;
            save(a);
            omni_update_log("Updates paused");
            break;
        }
        case B_UPD_RESUME:                      /* and check straight away */
            a->set.pause_until = 0;
            save(a);
            omni_update_log("Updates resumed");
            spawn(updater(), "check");
            a->us.state = UPD_CHECKING;
            break;
        case B_RESET_CANCEL:
            a->reset_confirm = 0;
            a->reset_type[0] = '\0';
            a->reset_status[0] = '\0';
            break;
        case B_RESET_ERASE:
            if (!a->reset_confirm) {
                a->reset_confirm = 1;
                a->reset_type[0] = '\0';
                a->reset_status[0] = '\0';
            } else if (strcmp(a->reset_type, "ERASE") == 0) {
                reset_start(a);
            } else {
                snprintf(a->reset_status, sizeof(a->reset_status),
                         "Type ERASE in all capitals first.");
            }
            break;
        case B_RESET_REBOOT:
            sync();
            reboot(RB_AUTOBOOT);
            break;
        default: break;
        }
        break;
    default:
        break;
    }
}

static int zone_at(const struct app *a, int x, int y)
{
    int i;
    for (i = a->nz - 1; i >= 0; i--)
        if (x >= a->z[i].x && x < a->z[i].x + a->z[i].w &&
            y >= a->z[i].y && y < a->z[i].y + a->z[i].h)
            return i;
    return -1;
}

/* returns 1 to quit */
static int on_key(struct app *a, int key, char ch)
{
    const struct zone *fz = (a->focus >= 0 && a->focus < a->nz) ? &a->z[a->focus] : NULL;

    if (a->reset_running)
        return 0;                   /* the reinstall owns the screen */
    if (a->reset_confirm) {
        if (key == K_ESC) {
            a->reset_confirm = 0;
            a->reset_type[0] = '\0';
            return 0;
        }
        if (key == K_BACKSPACE) {
            size_t n = strlen(a->reset_type);

            if (n)
                a->reset_type[n - 1] = '\0';
            return 0;
        }
        if (key == K_ENTER || key == K_KPENTER) {
            if (strcmp(a->reset_type, "ERASE") == 0)
                reset_start(a);
            else
                snprintf(a->reset_status, sizeof(a->reset_status),
                         "Type ERASE in all capitals first.");
            return 0;
        }
        if (ch >= 32 && ch < 127 && key != K_TAB &&
            strlen(a->reset_type) < sizeof(a->reset_type) - 1) {
            size_t n = strlen(a->reset_type);

            a->reset_type[n] = ch;
            a->reset_type[n + 1] = '\0';
            return 0;
        }
        return 0;
    }
    if (a->pw_open && a->pw_field >= 0 && (!fz || fz->kind == Z_FIELD || fz->kind == Z_NAV ||
                                           a->focus < 0)) {
        char *f = a->pw[a->pw_field];
        size_t n = strlen(f);
        if (key == K_BACKSPACE) {
            if (n) f[n - 1] = '\0';
            return 0;
        }
        if (key == K_ENTER || key == K_KPENTER) {  /* next field, then save */
            if (a->pw_field < 2)
                a->pw_field++;
            else
                pw_save(a);
            return 0;
        }
        if (key == K_ESC) {
            a->pw_open = 0;
            memset(a->pw, 0, sizeof(a->pw));
            return 0;
        }
        if (ch >= 32 && ch < 127 && key != K_TAB) {
            if (n + 1 < sizeof(a->pw[0])) {
                f[n] = ch;
                f[n + 1] = '\0';
            }
            return 0;
        }
    }
    switch (key) {
    case K_ESC:
        return 1;
    case K_TAB:
        if (a->nz)
            a->focus = (a->focus + 1) % a->nz;
        if (a->focus >= 0 && a->z[a->focus].kind == Z_FIELD)
            a->pw_field = a->z[a->focus].arg;
        break;
    case K_UP: case K_DOWN:
        if (!fz || fz->kind == Z_NAV) {
            set_page(a, a->page + (key == K_UP ? -1 : 1));
            a->focus = a->page;                 /* nav zones come first */
        } else {
            a->focus = (a->focus + (key == K_UP ? a->nz - 1 : 1)) % a->nz;
        }
        break;
    case K_LEFT: case K_RIGHT:
        if (fz && (fz->kind == Z_WALL || fz->kind == Z_ACCENT || fz->kind == Z_ZPREV ||
                   fz->kind == Z_ZNEXT || fz->kind == Z_ALIGN))
            activate(a, fz, key == K_LEFT ? -1 : 1);
        break;
    case K_ENTER: case K_KPENTER: case K_SPACE:
        if (fz)
            activate(a, fz, 0);
        break;
    default:
        break;
    }
    return 0;
}

#ifndef OMNI_SETTINGS_NO_MAIN
int main(int argc, char **argv)
{
    struct app *a = &g_a;
    int h = WIN_H, quit = 0;

    signal(SIGCHLD, SIG_IGN);                   /* spawned helpers reap themselves */
    memset(a, 0, sizeof(*a));
    a->focus = -1;
    a->pw_field = -1;
    a->reset_disk = 0;
    a->reset_rc = -1;
    a->reset_pid = -1;
    omni_settings_load(&a->set);
    omni_settings_apply_tz(&a->set);
    if (argc > 1) {                             /* "omnios-settings update" etc. */
        int i;
        for (i = 0; i < PG_COUNT; i++)
            if (strncasecmp(argv[1], g_pages[i].name, strlen(argv[1])) == 0)
                a->page = i;
        if (strcmp(argv[1], "update") == 0)
            a->page = PG_UPDATE;
    }
    if (omni_client_open(&a->c, "Settings") < 0)
        return 127;
    if (a->c.screen_h > 0 && h > a->c.screen_h - OMNI_TASKBAR_H - 24)
        h = a->c.screen_h - OMNI_TASKBAR_H - 24;
    if (omni_client_window(&a->c, "Settings", WIN_W, h) < 0) {
        omni_client_close(&a->c);
        return 127;
    }
    omni_client_glass(&a->c, OMNI_GLASS_LIGHT);
    a->w = WIN_W;
    a->h = h - OMNI_WM_TITLE_H;
    omni_update_read(&a->us);
    draw(a);

    while (!quit) {
        struct omni_client_event e;
        struct pollfd pf = { a->c.fd, POLLIN, 0 };
        int timeout = (a->page == PG_TIME || a->page == PG_UPDATE ||
                       a->page == PG_NETWORK || a->page == PG_RESET)
                      ? 1000
                      : -1;
        int r, changed = 0;

        r = poll(&pf, 1, timeout);
        if (r < 0)
            continue;                           /* interrupted */
        if (r == 0) {                           /* tick: clock / update status */
            if (a->page == PG_RESET) {
                if (a->reset_running) {
                    reset_reap(a);
                    changed = 1;
                }
            } else if (a->page == PG_UPDATE) {
                struct omni_update_status old = a->us;
                omni_update_read(&a->us);
                changed = memcmp(&old, &a->us, sizeof(old)) != 0;
            } else {
                changed = 1;
            }
        } else {
            while (!quit && (r = omni_client_poll(&a->c, &e)) > 0) {
                if (e.type == 3) {
                    quit = 1;
                } else if (e.type == 2 && e.pressed && e.key == 1) {
                    int zi = zone_at(a, e.x, e.y);
                    if (zi >= 0) {
                        struct zone z = a->z[zi];
                        a->focus = -1;
                        activate(a, &z, 0);
                        changed = 1;
                    }
                } else if (e.type == 1 && e.pressed) {
                    quit = on_key(a, e.key, e.text);
                    changed = 1;
                }
            }
            if (r < 0)
                quit = 1;                       /* the desktop went away */
        }
        if (a->page == PG_RESET)
            reset_reap(a);
        if (changed && !quit)
            draw(a);
    }
    omni_client_close(&a->c);
    return 0;
}
#endif
