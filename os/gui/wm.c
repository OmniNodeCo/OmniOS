/*
 * OmniOS — os/gui/wm.c
 *
 * Window manager + display server core.
 *
 * The server owns the framebuffer. Windows have a 32-bit backing store which
 * clients draw into via protocol commands; painting blits each visible
 * window (front to back, clipped to the desktop) onto the screen so
 * overlapping windows composite correctly, then draws the title chrome.
 *
 * The server also routes mouse/keyboard input to whichever client owns the
 * active window.
 */
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "wm.h"
#include "theme.h"
#include "font.h"

/* ------------------------------------------------------------------ */
/* low-level helpers                                                  */
/* ------------------------------------------------------------------ */

/* Colours are 0xRRGGBB. A top byte T makes one see-through (for glass
 * windows): its alpha is 255 - T, so plain 0x00RRGGBB stays opaque. */
static uint32_t to_argb(unsigned long v)
{
    return ((uint32_t)(255 - ((v >> 24) & 255)) << 24) | ((uint32_t)v & 0xffffff);
}

static uint32_t parse_color(const char *s)
{
    return to_argb(strtoul(s, NULL, 16));
}

/* a -> b by t/255, colour only */
static uint32_t mix_rgb(uint32_t a, uint32_t b, unsigned t)
{
    uint32_t rb = ((b & 0xff00ff) * t + (a & 0xff00ff) * (255 - t) + 0x800080) >> 8;
    uint32_t g  = ((b & 0x00ff00) * t + (a & 0x00ff00) * (255 - t) + 0x008000) >> 8;
    return (rb & 0xff00ff) | (g & 0x00ff00);
}

static int send_line(int fd, const char *line)
{
    return proto_send(fd, line);
}

static int send_word(int fd, const char *verb, long a, long b, long c)
{
    char line[128];
    long num[3] = { a, b, c };
    proto_build(line, sizeof(line), verb, 3, num);
    return send_line(fd, line);
}

/* ------------------------------------------------------------------ */
/* window management                                                  */
/* ------------------------------------------------------------------ */

void omni_wm_init(struct omni_wm *wm, struct raster *screen)
{
    int i;
    memset(wm, 0, sizeof(*wm));
    wm->screen = *screen;
    wm->listen_fd = -1;
    for (i = 0; i < OMNI_WM_MAX_CLI; i++)
        wm->clients[i].fd = -1;
}

/* ------------------------------------------------------------------ */
/* window chrome                                                      */
/* ------------------------------------------------------------------ */

#define WM_RADIUS 8                 /* rounded window corners            */
#define WM_BTN_W  46                /* caption button width              */

static uint32_t win_icon(struct omni_wm *wm, const struct omni_win *w,
                         char *glyph)
{
    uint32_t c;
    *glyph = w->title[0] ? w->title[0] : '?';
    c = wm->icon_for ? wm->icon_for(w->title, glyph) : 0;
    return c ? c : TH_ACCENT;
}

/* anti-aliased diagonal cross, half-size n, centred on (cx, cy) */
static void draw_cross(struct raster *r, int cx, int cy, int n, uint32_t c)
{
    int i;
    for (i = -n; i <= n; i++) {
        th_px(r, cx + i, cy + i, c, 255);
        th_px(r, cx + i, cy - i, c, 255);
        if (i < n) {                        /* soften the stair steps */
            th_px(r, cx + i + 1, cy + i, c, 70);
            th_px(r, cx + i, cy + i + 1, c, 70);
            th_px(r, cx + i + 1, cy - i, c, 70);
            th_px(r, cx + i, cy - i - 1, c, 70);
        }
    }
}

/* chrome zone under the pointer, if w is the topmost window there */
static int hover_zone(struct omni_wm *wm, struct omni_win *w)
{
    if (omni_wm_at(wm, wm->pointer_x, wm->pointer_y) != w)
        return 0;
    return omni_wm_hit(w, wm->pointer_x, wm->pointer_y);
}

/* corner square k (0 TL, 1 TR, 2 BL, 3 BR) origin */
static void corner_origin(const struct omni_win *w, int k, int *ox, int *oy)
{
    *ox = (k & 1) ? w->x + w->w - WM_RADIUS : w->x;
    *oy = (k & 2) ? w->y + w->h - WM_RADIUS : w->y;
}

/* Title bars are glass: what is behind the window, frosted, with a light
 * (or, for dark apps, a dark) tint; the focused window's is clearer and
 * has a sheen. Glass windows (GLASS) are glass all over: their
 * see-through pixels show the frosted desktop, tinted by the app. */
static const struct th_glass g_title_glass[2][2] = {      /* [dark][active] */
    { { 0xe8ebf0, 176, 20, 360, 3, 10 }, { 0xf6f8fb, 112, 20, 480, 3, 56 } },
    { { 0x24272f, 200, 20, 320, 3, 0 },  { 0x191c23, 132, 20, 460, 3, 18 } },
};
static const struct th_glass g_body_glass = { 0, 0, 20, 400, 3, 0 };
static struct th_glass_cache g_glass_cache[OMNI_WM_MAX_WIN];   /* per window */
#define WM_SOLID_LIGHT 0xf3f4f6     /* glass apps without transparency    */
#define WM_SOLID_DARK  0x1c1f26

void omni_wm_draw_icon(struct omni_wm *wm, const struct omni_win *w,
                       struct raster *r, int x, int y, int size)
{
    char glyph;
    uint32_t c;
    if (w->icon_px) {
        th_pixmap(r, x, y, size, w->icon_px, OMNI_ICON_PX);
        return;
    }
    if (w->icon_glyph) {
        th_icon(r, x, y, size, w->icon_rgb ? w->icon_rgb : TH_ACCENT, w->icon_glyph);
        return;
    }
    c = win_icon(wm, w, &glyph);
    th_icon(r, x, y, size, c, glyph);
}

static void paint_window(struct omni_wm *wm, struct omni_win *w, int active)
{
    struct raster *s = &wm->screen;
    const int R = WM_RADIUS, T = OMNI_WM_TITLE_H;
    uint32_t under[4][WM_RADIUS * WM_RADIUS];
    int dark = w->glass == OMNI_GLASS_DARK, glassy = th_glass_on;
    uint32_t ink = dark ? (active ? 0xf3f5f9 : 0x9aa3b2)
                        : (active ? TH_TITLE_TEXT : TH_TITLE_TEXT_2);
    unsigned edge = active ? 64 : 44;           /* outline darkness      */
    int bx_close = w->x + w->w - WM_BTN_W, bx_min = bx_close - WM_BTN_W;
    int hz = hover_zone(wm, w);
    int k, i, j, dy, src_y, src_h;

    /* 1. soft drop shadow, deeper for the active window */
    if (active)
        th_shadow(s, w->x, w->y, w->w, w->h, R, 22, 7, 110);
    else
        th_shadow(s, w->x, w->y, w->w, w->h, R, 12, 3, 60);

    /* 2. remember what the rounded corners will let show through */
    for (k = 0; k < 4; k++) {
        int ox, oy;
        corner_origin(w, k, &ox, &oy);
        for (j = 0; j < R; j++)
            for (i = 0; i < R; i++) {
                int xx = ox + i, yy = oy + j;
                under[k][j * R + i] =
                    (xx >= 0 && yy >= 0 && xx < s->w && yy < s->h)
                        ? s->bits[(size_t)yy * (size_t)s->stride + (size_t)xx] : 0;
            }
    }

    /* 3. title bar: glass (or solid without transparency effects), the
     * app icon, the title, minimize + close caption buttons */
    if (!glassy) {
        th_fill_a(s, w->x, w->y, w->w, T,
                  dark ? (active ? 0x202329 : 0x2b2e35)
                       : (active ? TH_TITLE_ACTIVE : TH_TITLE_IDLE), 255);
    } else {
        /* frosted again only when what is behind the window changed */
        struct th_glass_cache *gc = &g_glass_cache[w - wm->wins];
        int gh = w->glass ? w->h : T;
        uint64_t salt = (uint64_t)(w->glass * 4 + active * 2 + dark) * 0x9e3779b97f4a7c15ull;
        if (!th_cache_restore(gc, s, w->x, w->y, w->w, gh, salt)) {
            if (w->glass) {
                struct th_glass t = g_title_glass[dark][active];
                th_glass(s, w->x, w->y, w->w, w->h, 0, &g_body_glass);   /* all of it */
                t.blur = 0;                     /* frosted already: tint */
                t.sat = 256;
                t.grain = 0;
                th_glass(s, w->x, w->y, w->w, T, 0, &t);
            } else {
                th_glass(s, w->x, w->y, w->w, T, 0, &g_title_glass[0][active]);
            }
            th_cache_store(gc, s);
        }
    }
    omni_wm_draw_icon(wm, w, s, w->x + 10, w->y + (T - 16) / 2, 16);
    th_text_clip(s, w->title, w->x + 34, w->y + (T - 8) / 2, ink,
                 bx_min - (w->x + 34) - 6);
    if (hz == 10) {
        if (glassy)
            th_fill_a(s, bx_min, w->y, WM_BTN_W, T, dark ? 0xffffff : 0x000000,
                      dark ? 30 : 20);
        else
            th_fill_a(s, bx_min, w->y, WM_BTN_W, T, dark ? 0x3a3d44 : TH_CAPTION_HOVER, 255);
    }
    if (hz == 2)
        th_fill_a(s, bx_close, w->y, WM_BTN_W, T, TH_CLOSE_HOVER, 255);
    th_fill_a(s, bx_min + WM_BTN_W / 2 - 5, w->y + T / 2, 11, 1, ink, 255);
    draw_cross(s, bx_close + WM_BTN_W / 2, w->y + T / 2, 5,
               hz == 2 ? 0xffffff : ink);
    if (!w->glass)                              /* glass: one slab */
        th_fill_a(s, w->x, w->y + T - 1, w->w, 1, 0x000000, 18);

    /* 4. client area from the backing store (windows resized larger than
     * their surface get a neutral fill instead of showing through);
     * glass windows' pixels go over the frosted glass by their alpha */
    dy = w->y + T;
    src_y = 0;
    src_h = w->h - T;
    if (dy < 0) {
        src_y = -dy;
        src_h -= src_y;
        dy = 0;
    }
    if (src_h > 0) {
        uint32_t fill = w->glass ? (dark ? WM_SOLID_DARK : WM_SOLID_LIGHT) : 0xf3f4f6;
        unsigned fa = (w->glass && glassy) ? 200 : 255;
        if (w->glass) {
            if (!glassy)
                th_fill_a(s, w->x, dy, w->w, src_h, fill, 255);
            th_compose(s, &w->surface, w->x, dy, 0, src_y, w->w, src_h);
        } else {
            raster_blit_clip(s, &w->surface, w->x, dy, 0, src_y, w->w, src_h);
        }
        if (w->w > w->surface.w)
            th_fill_a(s, w->x + w->surface.w, dy, w->w - w->surface.w, src_h, fill, fa);
        if (src_y + src_h > w->surface.h) {
            int top = w->surface.h - src_y;
            if (top < 0) top = 0;
            th_fill_a(s, w->x, dy + top, w->w, src_h - top, fill, fa);
        }
    }

    /* 5. hairline outline (straight parts; the arcs are done below), and
     * the glass's edge catching the light */
    th_fill_a(s, w->x + R, w->y, w->w - 2 * R, 1, 0x000000, edge);
    th_fill_a(s, w->x + R, w->y + w->h - 1, w->w - 2 * R, 1, 0x000000, edge);
    th_fill_a(s, w->x, w->y + R, 1, w->h - 2 * R, 0x000000, edge);
    th_fill_a(s, w->x + w->w - 1, w->y + R, 1, w->h - 2 * R, 0x000000, edge);
    if (glassy && w->glass)
        th_glass_rim(s, w->x + 1, w->y + 1, w->w - 2, w->h - 2, R - 1,
                     dark ? 76 : 150, dark ? 24 : 44);
    else if (glassy)
        th_fill_a(s, w->x + R, w->y + 1, w->w - 2 * R, 1, 0xffffff, active ? 160 : 96);

    /* 6. round the corners: outline arc, then blend with what was below */
    for (k = 0; k < 4; k++) {
        int ox, oy;
        corner_origin(w, k, &ox, &oy);
        for (j = 0; j < R; j++)
            for (i = 0; i < R; i++) {
                int xx = ox + i, yy = oy + j;
                int cx = (k & 1) ? R - 1 - i : i;   /* mirror to top-left */
                int cy = (k & 2) ? R - 1 - j : j;
                unsigned cov, ring;
                uint32_t *p, pix;
                float fx, fy, d;

                if (xx < 0 || yy < 0 || xx >= s->w || yy >= s->h)
                    continue;
                cov = th_corner_cov(cx, cy, R);
                p = s->bits + (size_t)yy * (size_t)s->stride + (size_t)xx;
                fx = (float)R - ((float)cx + 0.5f);
                fy = (float)R - ((float)cy + 0.5f);
                d = sqrtf(fx * fx + fy * fy) - ((float)R - 0.5f);
                d = d < 0 ? -d : d;
                ring = d < 1.0f ? (unsigned)((1.0f - d) * (float)edge) : 0;
                pix = th_blend(*p, 0x000000, ring);
                *p = th_blend(under[k][j * R + i], pix, cov);
            }
    }
}

struct omni_win *omni_wm_add(struct omni_wm *wm, const char *title,
                             int x, int y, int w, int h)
{
    struct omni_win *win = NULL;
    int i;

    for (i = 0; i < OMNI_WM_MAX_WIN; i++) {
        if (!wm->wins[i].used) {
            win = &wm->wins[i];
            break;
        }
    }
    if (!win)
        return NULL;

    memset(win, 0, sizeof(*win));
    win->used = 1;
    win->id = i + 1;
    win->client = -1;
    win->x = x;
    win->y = y;
    win->w = w;
    win->h = h;
    win->minw = 200;
    win->minh = OMNI_WM_TITLE_H + 40;
    snprintf(win->title, sizeof(win->title), "%s", title ? title : "");

    win->surface.bits = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    win->surface.w = w;
    win->surface.h = h;
    win->surface.stride = w;
    if (!win->surface.bits) {
        win->used = 0;
        return NULL;
    }

    /* insert at front of z-order */
    for (i = wm->nwin; i > 0; i--)
        wm->order[i] = wm->order[i - 1];
    wm->order[0] = win;
    wm->nwin++;
    wm->active = win;
    return win;
}

static struct omni_win *topmost_visible(struct omni_wm *wm)
{
    int i;
    for (i = 0; i < wm->nwin; i++)
        if (!wm->order[i]->minimized)
            return wm->order[i];
    return NULL;
}

void omni_wm_close(struct omni_wm *wm, struct omni_win *w)
{
    int i, j;

    for (i = 0; i < wm->nwin; i++) {
        if (wm->order[i] == w) {
            for (j = i; j < wm->nwin - 1; j++)
                wm->order[j] = wm->order[j + 1];
            wm->nwin--;
            break;
        }
    }
    if (wm->cdmg_win == w) {
        wm->cdmg = 0;
        wm->cdmg_win = NULL;
    }
    free(w->surface.bits);
    free(w->icon_px);
    th_cache_free(&g_glass_cache[w - wm->wins]);
    memset(w, 0, sizeof(*w));

    if (wm->active == w)
        wm->active = topmost_visible(wm);
    wm->dirty = 1;
}

/* the X button: tell the owning app its window closed, then destroy it */
void omni_wm_request_close(struct omni_wm *wm, struct omni_win *w)
{
    if (w->client >= 0 && w->client < OMNI_WM_MAX_CLI &&
        wm->clients[w->client].fd >= 0)
        send_word(wm->clients[w->client].fd, "CLOSE", w->id, 0, 0);
    omni_wm_close(wm, w);
}

void omni_wm_minimize(struct omni_wm *wm, struct omni_win *w)
{
    w->minimized = 1;
    if (wm->active == w)
        wm->active = topmost_visible(wm);
    wm->dirty = 1;
}

void omni_wm_raise(struct omni_wm *wm, struct omni_win *w)
{
    int i;
    w->minimized = 0;
    wm->active = w;
    wm->dirty = 1;
    for (i = 0; i < wm->nwin; i++) {
        if (wm->order[i] == w) {
            memmove(&wm->order[1], &wm->order[0],
                    (size_t)i * sizeof(wm->order[0]));
            wm->order[0] = w;
            break;
        }
    }
    wm->active = w;
}

struct omni_win *omni_wm_find(struct omni_wm *wm, int win_id)
{
    int i;
    for (i = 0; i < OMNI_WM_MAX_WIN; i++)
        if (wm->wins[i].used && wm->wins[i].id == win_id)
            return &wm->wins[i];
    return NULL;
}

struct omni_win *omni_wm_at(struct omni_wm *wm, int x, int y)
{
    int i;
    for (i = 0; i < wm->nwin; i++) {
        struct omni_win *w = wm->order[i];
        if (w->minimized)
            continue;
        if (x >= w->x && x < w->x + w->w &&
            y >= w->y && y < w->y + w->h)
            return w;
    }
    return NULL;
}

int omni_wm_hit(struct omni_win *w, int x, int y)
{
    const int E = 5, T = OMNI_WM_TITLE_H;
    int rx = x - w->x, ry = y - w->y;

    if (rx < 0 || ry < 0 || rx >= w->w || ry >= w->h)
        return 0;

    /* caption buttons take precedence over the top-right corner */
    if (ry < T && rx >= w->w - WM_BTN_W)        return 2;
    if (ry < T && rx >= w->w - 2 * WM_BTN_W)    return 10;

    if (rx < E && ry < E)                       return 3;
    if (rx < E && ry >= w->h - E)               return 7;
    if (rx >= w->w - E && ry >= w->h - E)       return 5;
    if (rx < E)                                 return 4;
    if (ry < T)                                 return 1;
    if (rx >= w->w - E)                         return 6;
    if (ry >= w->h - E)                         return 8;

    return 0;
}

/* The wheel scrolls the app under the pointer (a BTN message with button
 * 4-7) and nothing else: no raise, no drag, no caption buttons. The wheel
 * sends presses without releases, so treated as a click it would start a
 * drag that never ends, or close a window scrolled over its X. */
void omni_wm_wheel(struct omni_wm *wm, int x, int y, int btn)
{
    struct omni_win *w = omni_wm_at(wm, x, y);
    char line[128];
    long num[5];

    if (!w || w->minimized || omni_wm_hit(w, x, y) != 0 ||
        y - w->y < OMNI_WM_TITLE_H)
        return;                             /* frame, caption, edges */
    if (w->client < 0 || w->client >= OMNI_WM_MAX_CLI ||
        wm->clients[w->client].fd < 0)
        return;
    num[0] = w->id;
    num[1] = x - w->x;
    num[2] = y - w->y - OMNI_WM_TITLE_H;
    num[3] = btn;
    num[4] = 1;
    proto_build(line, sizeof(line), "BTN", 5, num);
    send_line(wm->clients[w->client].fd, line);
}

int omni_wm_button(struct omni_wm *wm, int x, int y, int btn, int pressed)
{
    if (btn >= 4 && btn <= 7) {             /* the wheel is not a click */
        if (pressed)
            omni_wm_wheel(wm, x, y, btn);
        return 0;
    }
    if (pressed) {
        struct omni_win *w = omni_wm_at(wm, x, y);
        int zone;

        if (!w) {
            if (wm->active)
                wm->dirty = 1;
            wm->active = NULL;
            return 0;
        }
        omni_wm_raise(wm, w);
        wm->button_down = 1;
        wm->button_which = btn;
        zone = omni_wm_hit(w, x, y);

        if (zone == 2) {
            omni_wm_request_close(wm, w);
            return 0;
        }
        if (zone == 10) {
            wm->button_down = 0;
            omni_wm_minimize(wm, w);
            return 0;
        }
        if (zone == 1 || zone >= 3) {
            wm->drag = zone;
            wm->drag_offx = x - w->x;
            wm->drag_offy = y - w->y;
            return 0;
        }
        /* click inside client area: report to the owning client */
        if (w->client >= 0 && w->client < OMNI_WM_MAX_CLI) {
            char line[128];
            long num[5] = { w->id, x - w->x, y - w->y - OMNI_WM_TITLE_H,
                            btn, 1 };
            proto_build(line, sizeof(line), "BTN", 5, num);
            send_line(wm->clients[w->client].fd, line);
        }
        return 0;
    }

    wm->button_down = 0;
    wm->drag = 0;
    return 0;
}

int omni_wm_motion(struct omni_wm *wm, int x, int y)
{
    struct omni_win *w;

    wm->pointer_x = x;
    wm->pointer_y = y;

    /* over the focused app's content: tell it where (hover effects) */
    w = wm->active;
    if (!wm->drag && w && !w->minimized && w->client >= 0 && w->client < OMNI_WM_MAX_CLI &&
        wm->clients[w->client].want_ptr &&
        x >= w->x && x < w->x + w->w && y >= w->y + OMNI_WM_TITLE_H && y < w->y + w->h &&
        wm->clients[w->client].fd >= 0) {
        char line[96];
        long num[3] = { w->id, x - w->x, y - w->y - OMNI_WM_TITLE_H };
        proto_build(line, sizeof(line), "PTR", 3, num);
        send_line(wm->clients[w->client].fd, line);
    }

    if (!wm->button_down || !wm->drag)
        return 0;

    w = wm->active;
    if (!w)
        return 0;

    switch (wm->drag) {
    case 1:
        w->x = x - wm->drag_offx;
        w->y = y - wm->drag_offy;
        if (w->x < 0) w->x = 0;
        if (w->y < 0) w->y = 0;
        if (w->x + w->w > wm->screen.w) w->x = wm->screen.w - w->w;
        if (w->y + w->h > wm->screen.h) w->y = wm->screen.h - w->h;
        break;
    case 3: {
        int br_x = w->x + w->w, br_y = w->y + w->h;
        w->x = x < br_x - w->minw ? x : br_x - w->minw;
        w->y = y < br_y - w->minh ? y : br_y - w->minh;
        w->w = br_x - w->x;
        w->h = br_y - w->y;
        break;
    }
    case 9: {
        int bl_y = w->y + w->h;
        w->w = x - w->x;
        w->y = y < bl_y - w->minh ? y : bl_y - w->minh;
        w->h = bl_y - w->y;
        if (w->w < w->minw) w->w = w->minw;
        break;
    }
    case 7: {
        int tr_x = w->x + w->w;
        w->h = y - w->y;
        w->x = x < tr_x - w->minw ? x : tr_x - w->minw;
        w->w = tr_x - w->x;
        if (w->h < w->minh) w->h = w->minh;
        break;
    }
    case 4: {
        int r = w->x + w->w;
        w->x = x < r - w->minw ? x : r - w->minw;
        w->w = r - w->x;
        break;
    }
    case 6:
        w->w = x - w->x;
        if (w->w < w->minw) w->w = w->minw;
        break;
    case 8:
        w->h = y - w->y;
        if (w->h < w->minh) w->h = w->minh;
        break;
    case 5:
        w->w = x - w->x;
        w->h = y - w->y;
        if (w->w < w->minw) w->w = w->minw;
        if (w->h < w->minh) w->h = w->minh;
        break;
    default:
        break;
    }
    wm->dirty = 1;
    return 1;
}

int omni_wm_key(struct omni_wm *wm, int key, int pressed, char ch)
{
    struct omni_win *w = wm->active;
    if (!w || w->client < 0 || w->client >= OMNI_WM_MAX_CLI)
        return 0;
    {
        char line[128];
        long num[4] = { w->id, key, pressed, (unsigned char)ch };
        proto_build(line, sizeof(line), "KEY", 4, num);
        return send_line(wm->clients[w->client].fd, line) == 0;
    }
}

void omni_wm_paint(struct omni_wm *wm)
{
    int i;

    wm->dirty = 0;
    wm->cdmg = 0;
    wm->cdmg_win = NULL;

    /* desktop background: shell-provided wallpaper, else built-in gradient */
    if (wm->draw_background)
        wm->draw_background(wm);
    else
        raster_gradient_v(&wm->screen, 0, 0, wm->screen.w, wm->screen.h,
                          OMNI_COLOR_DESKTOP, omni_rgb(0x0a, 0x1e, 0x38));

    for (i = wm->nwin - 1; i >= 0; i--) {
        struct omni_win *w = wm->order[i];
        if (!w->minimized)
            paint_window(wm, w, w == wm->active);
    }

    /* last step of the frame: the shell draws its chrome (taskbar, Start
     * menu, banner) into the scene and presents the changed blocks to the
     * device. */
    if (wm->finish)
        wm->finish(wm);
}

/* ------------------------------------------------------------------ */
/* display-server socket handling                                     */
/* ------------------------------------------------------------------ */

int omni_wm_start(struct omni_wm *wm)
{
    struct sockaddr_un addr;
    int fd;

    unlink(OMNI_WM_SOCKET);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", OMNI_WM_SOCKET);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    wm->listen_fd = fd;
    return 0;
}

int omni_wm_fd(struct omni_wm *wm)
{
    return wm->listen_fd;
}

static int client_slot(struct omni_wm *wm)
{
    int i;
    for (i = 0; i < OMNI_WM_MAX_CLI; i++)
        if (wm->clients[i].fd < 0)
            return i;
    return -1;
}

void omni_wm_accept(struct omni_wm *wm)
{
    int fd, ci;

    fd = accept(wm->listen_fd, NULL, NULL);
    if (fd < 0)
        return;
    fcntl(fd, F_SETFL, O_NONBLOCK);

    ci = client_slot(wm);
    if (ci < 0) {
        send_line(fd, "ERR server full\n");
        close(fd);
        return;
    }
    wm->clients[ci].fd = fd;
    wm->clients[ci].hello = 0;
    wm->clients[ci].win = NULL;
}

static void drop_client(struct omni_wm *wm, int ci)
{
    struct omni_client *cl = &wm->clients[ci];
    if (cl->win)
        omni_wm_close(wm, cl->win);
    if (cl->fd >= 0)
        close(cl->fd);
    cl->fd = -1;
    cl->win = NULL;
    cl->hello = 0;
    cl->rxlen = 0;
    cl->rx[0] = '\0';
}

static int handle_line_inner(struct omni_wm *wm, int ci, const char *line);

/* one protocol line; drawing into a glass window blends with its alpha */
static int handle_line(struct omni_wm *wm, int ci, const char *line)
{
    int r = handle_line_inner(wm, ci, line);
    th_alpha = 0;
    return r;
}

/* a w x h block of pixels in a file under /tmp may be read (BLIT, WICON) */
static int tmp_pixels_ok(const char *path, int w, int h)
{
    return strncmp(path, "/tmp/", 5) == 0 && !strstr(path, "..") &&
           w > 0 && h > 0 && w <= 8192 && h <= 8192;
}

/* scratch buffer for reading BLIT pixel files in big chunks */
static uint32_t *g_blit_buf;
static size_t g_blit_cap;

/* Record that the window's surface rectangle (sx,sy,sw,sh) changed.
 * Clipped to the part of the surface the window actually shows (client
 * area) and stored in screen coordinates. */
static void content_damage(struct omni_wm *wm, struct omni_win *w,
                           int sx, int sy, int sw, int sh)
{
    struct raster *s = &w->surface;
    int cw = w->w < s->w ? w->w : s->w;
    int ch = w->h - OMNI_WM_TITLE_H;
    int x0, y0, x1, y1;

    if (ch > s->h)
        ch = s->h;
    if (cw <= 0 || ch <= 0)
        return;
    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (sx + sw > cw) sw = cw - sx;
    if (sy + sh > ch) sh = ch - sy;
    if (sw <= 0 || sh <= 0)
        return;

    x0 = w->x + sx;
    y0 = w->y + OMNI_WM_TITLE_H + sy;
    x1 = x0 + sw;
    y1 = y0 + sh;
    if (wm->cdmg && wm->cdmg_win != w) {
        /* two windows changed before the frame was composed: the fast
         * path tracks one window, so let the next paint redraw them all */
        wm->dirty = 1;
        return;
    }
    if (!wm->cdmg) {
        wm->cdmg = 1;
        wm->cdmg_win = w;
        wm->cdmg_x = x0;
        wm->cdmg_y = y0;
        wm->cdmg_w = sw;
        wm->cdmg_h = sh;
        return;
    }
    if (x0 < wm->cdmg_x) wm->cdmg_x = x0;
    if (y0 < wm->cdmg_y) wm->cdmg_y = y0;
    if (x1 > wm->cdmg_x + wm->cdmg_w) wm->cdmg_w = x1 - wm->cdmg_x;
    if (y1 > wm->cdmg_y + wm->cdmg_h) wm->cdmg_h = y1 - wm->cdmg_y;
}

int omni_wm_content_patch(struct omni_wm *wm, int *x, int *y, int *w, int *h)
{
    const int T = OMNI_WM_TITLE_H, R = WM_RADIUS;
    struct omni_win *win = wm->cdmg_win, *vis = NULL;
    int i, nvis = 0, cx0, cy0, cx1, cy1, px, py, pw, ph, sx, sy;

    if (!wm->cdmg || !win || wm->dirty || win->minimized)
        return 0;
    if (win->glass != OMNI_GLASS_OFF)
        return 0;
    for (i = 0; i < wm->nwin; i++) {
        if (wm->order[i]->minimized)
            continue;
        vis = wm->order[i];
        nvis++;
    }
    if (nvis != 1 || vis != win || wm->nwin < 1 || wm->order[0] != win)
        return 0;

    cx0 = win->x;
    cy0 = win->y + T;
    cx1 = win->x + win->w;
    cy1 = win->y + win->h;
    px = wm->cdmg_x;
    py = wm->cdmg_y;
    pw = wm->cdmg_w;
    ph = wm->cdmg_h;
    /* stay off the hairline outline and the rounded corners */
    if (px <= cx0 || py < cy0 || px + pw >= cx1 || py + ph >= cy1)
        return 0;
    if (py + ph > cy1 - R && (px < cx0 + R || px + pw > cx1 - R))
        return 0;
    sx = px - cx0;
    sy = py - cy0;
    if (sx < 0 || sy < 0 || sx + pw > win->surface.w || sy + ph > win->surface.h)
        return 0;

    raster_blit_clip(&wm->screen, &win->surface, cx0 + sx, cy0 + sy,
                     sx, sy, pw, ph);
    wm->cdmg = 0;
    *x = px;
    *y = py;
    *w = pw;
    *h = ph;
    return 1;
}

static int handle_line_inner(struct omni_wm *wm, int ci, const char *line)
{
    struct proto_msg m;
    struct omni_client *cl = &wm->clients[ci];
    char out[OMNI_PROTO_MAX_LINE];

    if (proto_parse(line, &m) < 0)
        return -1;

    if (!cl->hello) {
        if (strcmp(m.verb, "HELLO") != 0)
            return -1;
        cl->hello = 1;
        {
            long num[2] = { wm->screen.w, wm->screen.h };
            proto_build(out, sizeof(out), "HELLO", 2, num);
            send_line(cl->fd, out);
        }
        return 0;
    }

    if (strcmp(m.verb, "OPEN") == 0) {
        long w = m.num[0], h = m.num[1];
        int step = ci % 6;
        int x = (wm->screen.w - (int)w) / 2 - 70 + step * 28;
        int y = (wm->screen.h - OMNI_TASKBAR_H - (int)h) / 2 - 50 + step * 26;
        struct omni_win *win;

        if (m.n < 2 || w <= 0 || h <= 0) {
            send_line(cl->fd, "ERR OPEN needs width height title\n");
            return 0;
        }
        if (cl->win) {
            send_line(cl->fd, "ERR client already has a window\n");
            return 0;
        }
        if (x + w > wm->screen.w - 8) x = wm->screen.w - 8 - (int)w;
        if (y + h > wm->screen.h - OMNI_TASKBAR_H - 4)
            y = wm->screen.h - OMNI_TASKBAR_H - 4 - (int)h;
        if (x < 8) x = 8;
        if (y < 8) y = 8;
        win = omni_wm_add(wm, m.text[0] ? m.text : "OmniOS window",
                          x, y, (int)w, (int)h);
        if (!win) {
            send_line(cl->fd, "ERR window limit reached\n");
            return 0;
        }
        win->client = ci;
        cl->win = win;
        {
            long num[1] = { win->id };
            proto_build(out, sizeof(out), "OK", 1, num);
            send_line(cl->fd, out);
        }
        wm->dirty = 1;
        return 0;
    }

    if (strcmp(m.verb, "CLOSE") == 0 || strcmp(m.verb, "QUIT") == 0) {
        drop_client(wm, ci);
        wm->dirty = 1;
        return (strcmp(m.verb, "QUIT") == 0) ? 1 : 0;
    }

    if (!cl->win) {
        send_line(cl->fd, "ERR no window (OPEN first)\n");
        return 0;
    }
    th_alpha = cl->win->glass != OMNI_GLASS_OFF;

    if (strcmp(m.verb, "TITLE") == 0) {
        snprintf(cl->win->title, sizeof(cl->win->title), "%.*s",
                 (int)sizeof(cl->win->title) - 1, m.text);
        wm->dirty = 1;
    } else if (strcmp(m.verb, "RAISE") == 0) {
        omni_wm_raise(wm, cl->win);
        wm->dirty = 1;
    } else if (strcmp(m.verb, "CLEAR") == 0) {
        struct raster *s = &cl->win->surface;
        uint32_t c = m.text[0] ? parse_color(m.text) : OMNI_COLOR_FACE;
        raster_fill(s, 0, 0, s->w, s->h, c);
        content_damage(wm, cl->win, 0, 0, s->w, s->h);
    } else if (strcmp(m.verb, "FILL") == 0) {
        struct raster *s = &cl->win->surface;
        uint32_t c;
        if (m.n < 5) { send_line(cl->fd, "ERR FILL x y w h color\n"); return 0; }
        c = parse_color(m.text);
        raster_fill(s, (int)m.num[1], (int)m.num[2],
                    (int)m.num[3], (int)m.num[4], c);
        content_damage(wm, cl->win, (int)m.num[1], (int)m.num[2],
                       (int)m.num[3], (int)m.num[4]);
    } else if (strcmp(m.verb, "RFILL") == 0) {
        /* RFILL win x y w h radius color: anti-aliased rounded rect */
        struct raster *s = &cl->win->surface;
        int rw, rh, rad;
        if (m.n < 6) { send_line(cl->fd, "ERR RFILL x y w h radius color\n"); return 0; }
        rw = (int)m.num[3]; rh = (int)m.num[4]; rad = (int)m.num[5];
        if (rad > rw / 2) rad = rw / 2;
        if (rad > rh / 2) rad = rh / 2;
        if (rad < 0) rad = 0;
        {
            uint32_t c = parse_color(m.text);           /* see-through: over */
            th_round_rect(s, (int)m.num[1], (int)m.num[2], rw, rh, rad,
                          c & 0xffffff, c >> 24);
        }
        content_damage(wm, cl->win, (int)m.num[1], (int)m.num[2], rw, rh);
    } else if (strcmp(m.verb, "GRAD") == 0) {
        /* GRAD win x y w h c0 c1 vertical: linear gradient (decimal
         * colours) -- one message instead of dozens of FILL bands */
        struct raster *s = &cl->win->surface;
        int gx, gy, gw, gh, vert, i, j, i0, i1, j0, j1, span;
        uint32_t c0, c1;
        if (m.n < 8) { send_line(cl->fd, "ERR GRAD x y w h c0 c1 vertical\n"); return 0; }
        gx = (int)m.num[1]; gy = (int)m.num[2]; gw = (int)m.num[3]; gh = (int)m.num[4];
        c0 = to_argb((unsigned long)m.num[5]);      /* (see-through ok) */
        c1 = to_argb((unsigned long)m.num[6]);
        vert = m.num[7] != 0;
        span = (vert ? gh : gw) - 1;
        i0 = gx < 0 ? -gx : 0;  i1 = gw < s->w - gx ? gw : s->w - gx;   /* clip */
        j0 = gy < 0 ? -gy : 0;  j1 = gh < s->h - gy ? gh : s->h - gy;
        for (j = j0; j < j1; j++) {
            uint32_t *row = s->bits + (size_t)(gy + j) * (size_t)s->stride + gx;
            for (i = i0; i < i1; i++) {
                int k = vert ? j : i;
                unsigned t = span > 0 ? (unsigned)((long)k * 255 / span) : 0;
                unsigned a0 = c0 >> 24, a1 = c1 >> 24;
                uint32_t a = (a0 * (255 - t) + a1 * t + 127) / 255;
                row[i] = a << 24 | (mix_rgb(c0, c1, t) & 0xffffff);
            }
        }
        if (i1 > i0 && j1 > j0)
            content_damage(wm, cl->win, gx + i0, gy + j0, i1 - i0, j1 - j0);
    } else if (strcmp(m.verb, "ICON") == 0) {
        /* ICON win x y size rgb glyph: the gradient app icon of the
         * taskbar and Start menu (rgb decimal, glyph an ASCII code) */
        int size;
        char glyph;
        if (m.n < 6) { send_line(cl->fd, "ERR ICON x y size rgb glyph\n"); return 0; }
        size = (int)m.num[3];
        glyph = (char)(m.num[5] & 0x7f);
        if (size < 8) size = 8;
        if (size > 128) size = 128;
        th_icon(&cl->win->surface, (int)m.num[1], (int)m.num[2], size,
                (uint32_t)m.num[4] & 0xffffff, glyph >= 32 ? glyph : '?');
        content_damage(wm, cl->win, (int)m.num[1], (int)m.num[2], size, size);
    } else if (strcmp(m.verb, "TEXT2") == 0 || strcmp(m.verb, "TEXTT") == 0) {
        /* TEXT2 win x y fg text: 16 px smoothed text; TEXTT: 8 px.
         * Both transparent (drawn over what is there). */
        struct raster *s = &cl->win->surface;
        uint32_t fg;
        if (m.n < 4) { send_line(cl->fd, "ERR TEXT2/TEXTT x y fg text\n"); return 0; }
        fg = (uint32_t)m.num[3] & 0xffffff;
        if (m.verb[4] == '2') {
            th_text2x(s, m.text, (int)m.num[1], (int)m.num[2], fg);
            content_damage(wm, cl->win, (int)m.num[1], (int)m.num[2],
                           th_text2x_width(m.text) + 4, 24);
        } else {
            th_text(s, m.text, (int)m.num[1], (int)m.num[2], fg);
            content_damage(wm, cl->win, (int)m.num[1], (int)m.num[2],
                           th_text_width(m.text) + 2, 16);
        }
    } else if (strcmp(m.verb, "RECT") == 0) {
        struct raster *s = &cl->win->surface;
        uint32_t c;
        if (m.n < 5) { send_line(cl->fd, "ERR RECT x y w h color\n"); return 0; }
        c = parse_color(m.text);
        raster_rect(s, (int)m.num[1], (int)m.num[2],
                    (int)m.num[3], (int)m.num[4], c);
        content_damage(wm, cl->win, (int)m.num[1], (int)m.num[2],
                       (int)m.num[3], (int)m.num[4]);
    } else if (strcmp(m.verb, "PTRON") == 0) {
        cl->want_ptr = 1;
    } else if (strcmp(m.verb, "FTEXT") == 0) {
        /* FTEXT win x y w align size face fg text: TrueType text */
        struct raster *s = &cl->win->surface;
        int x, y, bw, align, px, face, tw;
        uint32_t fg;
        if (m.n < 8) { send_line(cl->fd, "ERR FTEXT x y w align size face fg text\n"); return 0; }
        x = (int)m.num[1]; y = (int)m.num[2]; bw = (int)m.num[3];
        align = (int)m.num[4]; px = (int)m.num[5]; face = (int)m.num[6];
        fg = (uint32_t)m.num[7] & 0xffffff;
        if (px < 6) px = 6;
        if (px > 120) px = 120;
        if (!font_ok()) {                       /* no fonts: the 8x8 font */
            tw = th_text_width(m.text);
            if (bw > 0 && align == 1) x += (bw - tw) / 2;
            if (bw > 0 && align == 2) x += bw - tw;
            if (px >= 18) th_text2x(s, m.text, x, y + font_ascent(px) - 14, fg);
            else th_text(s, m.text, x, y + font_ascent(px) - 8, fg);
        } else if (bw <= 0) {
            font_draw(s, m.text, x, y, px, face, fg);
        } else {
            tw = font_width(m.text, px, face);
            if (tw < bw && align == 1) x += (bw - tw) / 2;
            if (tw < bw && align == 2) x += bw - tw;
            font_draw_clip(s, m.text, x, y, px, face, fg, bw);
        }
        content_damage(wm, cl->win, x, y,
                       bw > 0 ? bw : font_width(m.text, px, face), 2 * px);
    } else if (strcmp(m.verb, "BLIT") == 0 || strcmp(m.verb, "BLITA") == 0) {
        /* BLIT win x y w h path: pixels from a file in /tmp, opaque;
         * BLITA: the same with their alpha (a glass window's picture) */
        struct raster *s = &cl->win->surface;
        int x, y, bw, bh, fd, keep_a = m.verb[4] == 'A';
        int i0, i1, j0, j1, j, rows_read, j_done;
        size_t rowb, cap, rows_per, need, off;
        if (m.n < 5) { send_line(cl->fd, "ERR BLIT x y w h path\n"); return 0; }
        x = (int)m.num[1]; y = (int)m.num[2]; bw = (int)m.num[3]; bh = (int)m.num[4];
        if (!tmp_pixels_ok(m.text, bw, bh)) {
            send_line(cl->fd, "ERR BLIT: bad size or path (must be in /tmp)\n");
            return 0;
        }
        fd = open(m.text, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            send_line(cl->fd, "ERR BLIT: cannot read the pixels\n");
            return 0;
        }
        /* clip the destination rectangle once, then read only the rows
         * that land on the surface, in large sequential chunks */
        i0 = x < 0 ? -x : 0;
        i1 = bw;
        if (x + i1 > s->w) i1 = s->w - x;
        j0 = y < 0 ? -y : 0;
        j1 = bh;
        if (y + j1 > s->h) j1 = s->h - y;
        if (i1 <= i0 || j1 <= j0) {
            close(fd);
            if (strncmp(m.text, "/tmp/.omni-blit-", 16) == 0)
                unlink(m.text);
            return 0;
        }
        rowb = (size_t)bw * sizeof(uint32_t);
        if (g_blit_cap < rowb * 8) {
            size_t want = rowb * 8;
            uint32_t *nb;
            if (want < 65536) want = 65536;
            if (want > 4u << 20) want = 4u << 20;
            nb = realloc(g_blit_buf, want);
            if (nb) {
                g_blit_buf = nb;
                g_blit_cap = want;
            }
        }
        if (g_blit_cap < rowb) {
            close(fd);
            if (strncmp(m.text, "/tmp/.omni-blit-", 16) == 0)
                unlink(m.text);
            send_line(cl->fd, "ERR BLIT: cannot read the pixels\n");
            return 0;
        }
        cap = g_blit_cap;
        rows_per = cap / rowb;
        if (rows_per < 1) rows_per = 1;
        j_done = j0;
        if (lseek(fd, (off_t)j0 * (off_t)rowb, SEEK_SET) < 0) {
            close(fd);
            if (strncmp(m.text, "/tmp/.omni-blit-", 16) == 0)
                unlink(m.text);
            send_line(cl->fd, "ERR BLIT: cannot read the pixels\n");
            return 0;
        }
        for (j = j0; j < j1; ) {
            int r, nr = (int)(j1 - j), k;
            if ((size_t)nr > rows_per) nr = (int)rows_per;
            need = (size_t)nr * rowb;
            off = 0;
            while (off < need) {
                ssize_t n = read(fd, (char *)g_blit_buf + off, need - off);
                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (n == 0)
                    break;
                off += (size_t)n;
            }
            rows_read = (int)(off / rowb);
            for (r = 0; r < rows_read; r++) {
                const uint32_t *src = g_blit_buf + (size_t)r * (size_t)bw + i0;
                uint32_t *dst = s->bits + (size_t)(y + j + r) * (size_t)s->stride
                              + (size_t)(x + i0);
                if (keep_a) {
                    memcpy(dst, src, (size_t)(i1 - i0) * sizeof(uint32_t));
                } else {
                    for (k = 0; k < i1 - i0; k++)
                        dst[k] = src[k] | 0xff000000u;
                }
            }
            j += rows_read;
            j_done = j;
            if (rows_read < nr)
                break;
        }
        close(fd);
        if (strncmp(m.text, "/tmp/.omni-blit-", 16) == 0)
            unlink(m.text);                     /* one file per BLIT */
        if (j_done > j0)
            content_damage(wm, cl->win, x + i0, y + j0, i1 - i0, j_done - j0);
    } else if (strcmp(m.verb, "GLASS") == 0) {
        /* GLASS win mode: 0 solid, 1 glass, 2 glass with a dark title */
        long mode = m.n >= 2 ? m.num[1] : 1;
        cl->win->glass = mode == OMNI_GLASS_DARK ? OMNI_GLASS_DARK
                       : mode ? OMNI_GLASS_LIGHT : OMNI_GLASS_OFF;
        wm->dirty = 1;
    } else if (strcmp(m.verb, "APPICON") == 0) {
        /* APPICON win rgb glyph: the app's icon, for the title bar and
         * the taskbar (an .omni app's, from its manifest) */
        if (m.n < 3) { send_line(cl->fd, "ERR APPICON rgb glyph\n"); return 0; }
        cl->win->icon_rgb = (uint32_t)m.num[1] & 0xffffff;
        cl->win->icon_glyph = (m.num[2] >= 32 && m.num[2] < 127) ? (char)m.num[2] : 0;
        wm->dirty = 1;
    } else if (strcmp(m.verb, "WICON") == 0) {
        /* WICON win path: the app's icon as a 48 x 48 picture (straight
         * 0xAARRGGBB, like BLITA) in a file under /tmp */
        const size_t n = (size_t)OMNI_ICON_PX * OMNI_ICON_PX * sizeof(uint32_t);
        uint32_t *px;
        int fd;
        if (!tmp_pixels_ok(m.text, OMNI_ICON_PX, OMNI_ICON_PX)) {
            send_line(cl->fd, "ERR WICON: the picture must be in /tmp\n");
            return 0;
        }
        fd = open(m.text, O_RDONLY | O_CLOEXEC);
        px = fd >= 0 ? malloc(n) : NULL;
        if (px && pread(fd, px, n, 0) == (ssize_t)n) {
            free(cl->win->icon_px);
            cl->win->icon_px = px;
            px = NULL;
            wm->dirty = 1;
        }
        free(px);
        if (fd >= 0)
            close(fd);
        if (strncmp(m.text, "/tmp/.omni-blit-", 16) == 0)
            unlink(m.text);
    } else if (strcmp(m.verb, "TEXT") == 0) {
        struct raster *s = &cl->win->surface;
        struct canvas cv;
        canvas_init(&cv, s, OMNI_COLOR_TEXT, OMNI_COLOR_FACE);
        canvas_text(&cv, m.text, (int)m.num[1], (int)m.num[2]);
        content_damage(wm, cl->win, 0, 0, s->w, s->h);
    } else if (strcmp(m.verb, "TEXTC") == 0) {
        /* TEXTC <win> <x> <y> <fg> <bg> <text>: explicit colours, clipped
         * at the window edge (no wrap: a wrap at the bottom would scroll
         * the client's whole surface). */
        struct raster *s = &cl->win->surface;
        struct canvas cv;
        if (m.n < 5) { send_line(cl->fd, "ERR TEXTC x y fg bg text\n"); return 0; }
        canvas_init(&cv, s, to_argb((unsigned long)m.num[3]),
                    to_argb((unsigned long)m.num[4]));
        cv.linewrap = 0;
        canvas_text(&cv, m.text, (int)m.num[1], (int)m.num[2]);
        content_damage(wm, cl->win, 0, 0, s->w, s->h);
    } else {
        char buf[OMNI_PROTO_MAX_LINE];
        snprintf(buf, sizeof(buf), "ERR unknown verb %s\n", m.verb);
        send_line(cl->fd, buf);
    }
    return 0;
}

/* Drain one client's socket into its per-client line buffer and dispatch
 * every complete line. Partial lines survive across calls, so fragmented
 * writes on the non-blocking socket are handled correctly.
 * Returns 0 (ok) or -1 (client dropped). */
int omni_wm_handle_client(struct omni_wm *wm, int ci)
{
    struct omni_client *cl = &wm->clients[ci];
    char tmp[1024];

    if (cl->fd < 0)
        return -1;

    for (;;) {
        ssize_t n = read(cl->fd, tmp, sizeof(tmp));
        int i;

        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            drop_client(wm, ci);
            wm->dirty = 1;
            return -1;
        }
        if (n == 0) {          /* EOF */
            drop_client(wm, ci);
            wm->dirty = 1;
            return -1;
        }

        for (i = 0; i < n; i++) {
            if (tmp[i] == '\n') {
                cl->rx[cl->rxlen] = '\0';
                cl->rxlen = 0;
                if (handle_line(wm, ci, cl->rx) == 1) {
                    drop_client(wm, ci);
                    wm->dirty = 1;
                    return -1;
                }
            } else if (cl->rxlen < OMNI_PROTO_MAX_LINE - 1) {
                cl->rx[cl->rxlen++] = tmp[i];
            } else {
                /* overlong line: drop the misbehaving client */
                drop_client(wm, ci);
                wm->dirty = 1;
                return -1;
            }
        }
    }
    return 0;
}
