/*
 * OmniOS — os/gui/client.h
 *
 * Client side of the OmniOS window protocol. Application binaries link this
 * and use it to create windows on the desktop shell (which owns the
 * framebuffer) and receive keyboard focus.
 */
#ifndef OMNI_OS_GUI_CLIENT_H
#define OMNI_OS_GUI_CLIENT_H

#include "../lib/omni.h"
#include "protocol.h"

struct omni_client_conn {
    int  fd;
    int  win;              /* window id assigned by the server, 0 = none */
    int  screen_w, screen_h;
};

/* connect + HELLO handshake; returns 0 on success */
int  omni_client_open(struct omni_client_conn *c, const char *appname);
void omni_client_close(struct omni_client_conn *c);

/* create a titled window; fills in w/h. Returns 0 on success.             */
int  omni_client_window(struct omni_client_conn *c, const char *title,
                        int w, int h);

/* Colours are 0xRRGGBB. In a glass window (omni_client_glass) they can
 * be see-through: OMNI_SEE(rgb, alpha) is rgb at alpha 0..255, and the
 * frosted desktop behind the window shows through the rest. CLEAR, FILL
 * and RECT set pixels to the colour; RFILL, text and icons go on top. */
#define OMNI_SEE(rgb, alpha) \
    ((uint32_t)(255 - ((alpha) & 255)) << 24 | ((uint32_t)(rgb) & 0xffffff))

/* make the window glass: OMNI_GLASS_LIGHT (light title bar) or
 * OMNI_GLASS_DARK (dark title bar), OMNI_GLASS_OFF = solid (wm.h) */
int  omni_client_glass(struct omni_client_conn *c, int mode);
/* the app's icon for its title bar and taskbar button: a glyph (as
 * th_icon draws them) on rgb, or a 48 x 48 picture (0xAARRGGBB) */
int  omni_client_appicon(struct omni_client_conn *c, uint32_t rgb, char glyph);
int  omni_client_wicon(struct omni_client_conn *c, const uint32_t *px48);

/* drawing primitives (window coordinates, title bar excluded) */
int  omni_client_clear(struct omni_client_conn *c, uint32_t rgb);
int  omni_client_fill(struct omni_client_conn *c, int x, int y, int w, int h,
                      uint32_t rgb);
int  omni_client_rect(struct omni_client_conn *c, int x, int y, int w, int h,
                      uint32_t rgb);
int  omni_client_text(struct omni_client_conn *c, int x, int y,
                      const char *s);
/* text in explicit colours (0xRRGGBB); every glyph cell is painted opaque */
int  omni_client_textc(struct omni_client_conn *c, int x, int y,
                       uint32_t fg, uint32_t bg, const char *s);

/* retrieve one pending event from the server: 1 = got event, 0 = none,
 * -1 = disconnected. Event semantics mirror struct omni_input + win id.  */
struct omni_client_event {
    int  type;             /* 1 key, 2 button, 3 closed, 4 wheel (key: 4 up,
                              5 down, 6 left, 7 right; x, y = pointer),
                              5 pointer moved (x, y)                    */
    int  key;
    int  pressed;
    char text;
    int  x, y;
};

int  omni_client_poll(struct omni_client_conn *c, struct omni_client_event *e);

/* modern drawing: anti-aliased filled rounded rectangle; transparent text
 * at 16 px (smoothed 2x) or 8 px, drawn over what is already there */
int  omni_client_rfill(struct omni_client_conn *c, int x, int y, int w, int h,
                       int radius, uint32_t rgb);
int  omni_client_text2(struct omni_client_conn *c, int x, int y, uint32_t fg,
                       const char *s);
int  omni_client_textt(struct omni_client_conn *c, int x, int y, uint32_t fg,
                       const char *s);
/* sleep until an event arrives or timeout_ms passes (-1 = forever);
 * returns > 0 if there is something to read, 0 on timeout, < 0 on error */
/* linear gradient from -> to, left to right (or top to bottom) */
int  omni_client_grad(struct omni_client_conn *c, int x, int y, int w, int h,
                      uint32_t from, uint32_t to, int vertical);
/* the rounded gradient app icon used by the taskbar and Start menu */
int  omni_client_icon(struct omni_client_conn *c, int x, int y, int size,
                      uint32_t rgb, char glyph);
int  omni_client_wait(struct omni_client_conn *c, int timeout_ms);

/* TrueType text (see FTEXT in protocol.h): face 0 regular, 1 bold, 2 light;
 * align 0 left, 1 centre, 2 right within x..x+w (w <= 0: just at x) */
enum { OMNI_ALIGN_LEFT, OMNI_ALIGN_CENTER, OMNI_ALIGN_RIGHT };
int  omni_client_ftext(struct omni_client_conn *c, int x, int y, int w, int align,
                       int size, int face, uint32_t fg, const char *s);
/* omni_client_textt text (same size and baseline), aligned in x..x+w and
 * cut with an ellipsis if it doesn't fit */
int  omni_client_textt_box(struct omni_client_conn *c, int x, int y, int w,
                           int align, uint32_t fg, const char *s);
/* change the window's title (taskbar, title bar) */
int  omni_client_title(struct omni_client_conn *c, const char *title);
/* ask for type 5 events (the pointer moved over the window) */
int  omni_client_want_pointer(struct omni_client_conn *c);
/* copy w x h pixels (0xAARRGGBB, rows stride apart) into the window;
 * blit makes them opaque, blita keeps their alpha (glass windows) */
int  omni_client_blit(struct omni_client_conn *c, int x, int y, int w, int h,
                      const uint32_t *px, int stride);
int  omni_client_blita(struct omni_client_conn *c, int x, int y, int w, int h,
                       const uint32_t *px, int stride);

#endif /* OMNI_OS_GUI_CLIENT_H */
