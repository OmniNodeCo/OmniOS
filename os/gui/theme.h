/*
 * OmniOS — os/gui/theme.h
 *
 * The desktop's look: palette plus the drawing toolkit behind it —
 * procedural wallpaper, alpha-blended and anti-aliased rounded
 * rectangles, soft drop shadows, transparent and 2x-smoothed text, app
 * icons and the OmniOS logo.
 *
 * Everything draws into native 32-bit rasters in RAM (the compositor's
 * back buffer or a window surface), so reading pixels back for blending
 * is cheap. Colours are 0xRRGGBB; alpha is 0..255.
 */
#ifndef OMNI_OS_GUI_THEME_H
#define OMNI_OS_GUI_THEME_H

#include "../lib/omni.h"

/* ---- palette ------------------------------------------------------- */
/* accent colour: set from the user's settings (Settings > Personalization) */
extern uint32_t th_accent;
#define TH_ACCENT        th_accent  /* default blue 0x3b82f6              */
#define TH_ACCENT_2      0x8b5cf6   /* violet                            */
#define TH_TITLE_ACTIVE  0xf7f8fb   /* window title bars                 */
#define TH_TITLE_IDLE    0xe6e9ef
#define TH_TITLE_TEXT    0x1a1d23
#define TH_TITLE_TEXT_2  0x8a919b   /* inactive title text               */
#define TH_CAPTION_HOVER 0xdde1e7   /* minimize button hover             */
#define TH_CLOSE_HOVER   0xe81123   /* close button hover                */
#define TH_TASKBAR       0x0b1020   /* taskbar tint (blended)            */
#define TH_PANEL         0x161b2c   /* start menu panel (blended)        */
#define TH_TEXT_LIGHT    0xf3f5f9
#define TH_TEXT_DIM      0x9aa3b2

/* ---- pixels ---------------------------------------------------------- */
/* Glass windows have see-through pixels (alpha < 255: the frosted desktop
 * shows through them). While th_alpha is set, blending onto such a pixel
 * is a real "over" - the colour goes on top and the pixel becomes more
 * opaque - instead of treating the pixel as solid. The display server sets
 * it while it draws into a glass window, and so do apps that draw glass
 * pictures themselves (omx). Pixels are straight (not premultiplied). */
extern int th_alpha;
uint32_t th_blend_over(uint32_t dst, uint32_t src, unsigned a);

static inline uint32_t th_blend(uint32_t dst, uint32_t src, unsigned a)
{
    uint32_t rb, g;
    if (a >= 255) return src | 0xff000000u;
    if (th_alpha && (dst >> 24) != 255) return th_blend_over(dst, src, a);
    if (a == 0)   return dst | 0xff000000u;
    rb = ((src & 0xff00ff) * a + (dst & 0xff00ff) * (255 - a) + 0x800080) >> 8;
    g  = ((src & 0x00ff00) * a + (dst & 0x00ff00) * (255 - a) + 0x008000) >> 8;
    return 0xff000000u | (rb & 0xff00ff) | (g & 0x00ff00);
}

/* blend one pixel, clipped to the raster */
static inline void th_px(struct raster *r, int x, int y, uint32_t rgb, unsigned a)
{
    if (x >= 0 && y >= 0 && x < r->w && y < r->h) {
        uint32_t *p = r->bits + (size_t)y * (size_t)r->stride + (size_t)x;
        *p = th_blend(*p, rgb, a);
    }
}

/* colour c lightened (amt > 0) or darkened (amt < 0), amt in -255..255 */
uint32_t th_shade(uint32_t c, int amt);

/* ---- shapes ---------------------------------------------------------- */
/* fill w x h with rgb at alpha a (clipped to the raster) */
void th_fill_a(struct raster *r, int x, int y, int w, int h, uint32_t rgb,
               unsigned a);
/* filled rounded rectangle, anti-aliased corners, blended at alpha a */
void th_round_rect(struct raster *r, int x, int y, int w, int h, int rad,
                   uint32_t rgb, unsigned a);
/* soft drop shadow of the rounded rect (x, y+dy, w, h): darkens pixels
 * outside (x, y, w, h), fading out over `blur` px; strength = max alpha */
void th_shadow(struct raster *r, int x, int y, int w, int h, int rad,
               int blur, int dy, unsigned strength);
/* frosted glass: blur the pixels of (x, y, w, h) in place (box blur of
 * radius `blur`, two passes ~ gaussian). Pixels outside a rounded rect of
 * corner radius rad (<= 16) stay sharp, so rounded panels look clean.   */
void th_frost(struct raster *r, int x, int y, int w, int h, int rad, int blur);
/* coverage (0..255) of pixel (px, py) of a top-left corner square of a
 * rounded rect with radius rad (mirror the coordinates for the others) */
unsigned th_corner_cov(int px, int py, int rad);

/* ---- glass ------------------------------------------------------------ */
/* A glass material: what is behind it, blurred (frosted), its colours made
 * a little richer (like light through glass), the tint laid over it, a
 * fine grain (no banding) and a sheen of light along the top. */
struct th_glass {
    uint32_t tint;              /* colour of the glass                    */
    unsigned tint_a;            /* ... its opacity, 0 (clear) .. 255      */
    int      blur;              /* how frosted: blur radius in px         */
    int      sat;               /* colour boost, 256 = none, 384 = 1.5x   */
    int      grain;             /* noise, 0 = none .. 8                   */
    unsigned sheen;             /* light along the top, 0..255            */
};
/* turn the rounded rect into glass (corners outside it stay as they are) */
void th_glass(struct raster *r, int x, int y, int w, int h, int rad,
              const struct th_glass *g);
/* the glass's edge: a fine light rim just inside the rounded rect, bright
 * along the top (light from above) and fainter down the sides */
void th_glass_rim(struct raster *r, int x, int y, int w, int h, int rad,
                  unsigned top, unsigned side);
/* Frosting is the costly part, so the result can be kept: restore()
 * hashes what is behind the region now (plus `salt`: how it is drawn);
 * if it is what was behind last time, it puts the kept glass back and
 * returns 1. Otherwise it returns 0: draw the glass, then store(). */
struct th_glass_cache {
    uint64_t key;
    int x, y, w, h;
    uint32_t *px;
    size_t cap;
    uint64_t pend_key;
    int pend_x, pend_y, pend_w, pend_h;
};
int  th_cache_restore(struct th_glass_cache *c, struct raster *r, int x, int y, int w, int h,
                      uint64_t salt);
void th_cache_store(struct th_glass_cache *c, const struct raster *r);
void th_cache_free(struct th_glass_cache *c);
/* window pixels with alpha (glass windows) over what r shows */
void th_compose(struct raster *dst, const struct raster *src, int dx, int dy,
                int sx, int sy, int w, int h);
/* transparency effects (Settings > Personalization > Colors): when off,
 * glass is drawn solid */
extern int th_glass_on;

/* ---- text (8x8 font, transparent background) ----------------------- */
int  th_text(struct raster *r, const char *s, int x, int y, uint32_t rgb);
int  th_text_bold(struct raster *r, const char *s, int x, int y, uint32_t rgb);
/* widths of th_text / th_text_bold text (TrueType when available) */
int  th_text_width(const char *s);
int  th_text_bold_width(const char *s);
/* clipped to max_w pixels; returns the width drawn */
int  th_text_clip(struct raster *r, const char *s, int x, int y, uint32_t rgb,
                  int max_w);
/* 16 px tall headings: the 8x8 font scaled 2x with Scale2x smoothing;
 * 14 px advance. Returns the width. */
int  th_text2x(struct raster *r, const char *s, int x, int y, uint32_t rgb);
int  th_text2x_width(const char *s);
/* big smooth text: the 8x8 font upscaled with repeated Scale2x to twice
 * `scale` (2, 4 or 8), then box-filtered down for anti-aliased edges.
 * Glyphs advance 7*scale px. Returns the width drawn. */
int  th_text_big(struct raster *r, const char *s, int x, int y, int scale,
                 uint32_t rgb);
int  th_text_big_width(const char *s, int scale);

/* ---- artwork ---------------------------------------------------------- */
/* the modern wallpaper, rendered once into w x h pixels */
void th_wallpaper(uint32_t *px, int w, int h);
/* the same composition in another palette: TH_WALL_* (Settings picks one) */
enum { TH_WALL_BLOOM, TH_WALL_AURORA, TH_WALL_SUNSET, TH_WALL_OCEAN,
       TH_WALL_ROSE, TH_WALL_GRAPHITE,
       /* painted scenes (scenes.c) */
       TH_WALL_DUNES, TH_WALL_PEAKS, TH_WALL_NIGHT, TH_WALL_LAGOON,
       TH_WALL_PRISM, TH_WALL_BOKEH, TH_WALL_COUNT };
#define TH_WALL_RIBBONS TH_WALL_DUNES     /* the Bloom family ends here */
/* draw scene `style` (TH_WALL_DUNES...) into w x h pixels; 0 if not a scene */
int  th_scene(uint32_t *px, int w, int h, int style);
void th_wallpaper_style(uint32_t *px, int w, int h, int style);
/* app icon: rounded square with a gentle gradient and the initial */
void th_icon(struct raster *r, int x, int y, int size, uint32_t rgb, char letter);
/* the classic lettered gradient tile (th_icon falls back to it) */
void th_letter_icon(struct raster *r, int x, int y, int size, uint32_t rgb,
                    char letter);
/* the OmniOS logo: a blue-to-violet ring, anti-aliased */
void th_logo(struct raster *r, int cx, int cy, int radius);
/* an n x n picture (straight 0xAARRGGBB, e.g. an app's own icon) drawn
 * at size x size, area-averaged when smaller */
void th_pixmap(struct raster *r, int x, int y, int size, const uint32_t *px, int n);

#endif /* OMNI_OS_GUI_THEME_H */
