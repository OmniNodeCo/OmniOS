/*
 * OmniOS — os/gui/client.c
 *
 * Client side of the OmniOS window protocol.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/select.h>

#include "client.h"

static int connect_socket(void)
{
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", OMNI_WM_SOCKET);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int omni_client_open(struct omni_client_conn *c, const char *appname)
{
    char line[OMNI_PROTO_MAX_LINE];
    char rbuf[OMNI_PROTO_MAX_LINE];
    long num[1] = { OMNI_PROTO_VERSION };
    struct proto_msg m;

    memset(c, 0, sizeof(*c));
    c->fd = -1;

    c->fd = connect_socket();
    if (c->fd < 0)
        return -1;

    /* HELLO <proto> <appname> */
    snprintf(line, sizeof(line), "HELLO %d %s\n", OMNI_PROTO_VERSION,
             appname ? appname : "app");
    if (proto_send(c->fd, line) < 0)
        goto fail;
    (void)num;

    /* read HELLO response, tolerate any initial OK/ERR ordering */
    for (;;) {
        if (proto_recv(c->fd, rbuf, sizeof(rbuf)) < 0)
            goto fail;
        if (rbuf[0] == '\0')
            continue;
        if (proto_parse(rbuf, &m) < 0)
            continue;
        if (strcmp(m.verb, "HELLO") == 0 && m.n >= 2) {
            c->screen_w = (int)m.num[0];
            c->screen_h = (int)m.num[1];
            return 0;
        }
        if (strcmp(m.verb, "ERR") == 0)
            goto fail;
    }

fail:
    close(c->fd);
    c->fd = -1;
    return -1;
}

void omni_client_close(struct omni_client_conn *c)
{
    if (c->fd >= 0) {
        proto_send(c->fd, "QUIT\n");
        close(c->fd);
    }
    c->fd = -1;
    c->win = 0;
}

int omni_client_window(struct omni_client_conn *c, const char *title,
                       int w, int h)
{
    char line[OMNI_PROTO_MAX_LINE];
    char rbuf[OMNI_PROTO_MAX_LINE];
    long num[2] = { w, h };
    struct proto_msg m;

    proto_build_text(line, sizeof(line), "OPEN", 2, num,
                     title ? title : "window");
    if (proto_send(c->fd, line) < 0)
        return -1;

    for (;;) {
        if (proto_recv(c->fd, rbuf, sizeof(rbuf)) < 0)
            return -1;
        if (rbuf[0] == '\0')
            continue;
        if (proto_parse(rbuf, &m) < 0)
            continue;
        if (strcmp(m.verb, "OK") == 0 && m.n >= 1) {
            c->win = (int)m.num[0];
            return 0;
        }
        if (strcmp(m.verb, "ERR") == 0)
            return -1;
    }
}

/* "RRGGBB", or "TTRRGGBB" for a see-through colour (OMNI_SEE) */
static void hex_color(char *out, size_t n, uint32_t rgb)
{
    if (rgb >> 24)
        snprintf(out, n, "%08x", (unsigned)rgb);
    else
        snprintf(out, n, "%06x", (unsigned)(rgb & 0xffffff));
}

int omni_client_clear(struct omni_client_conn *c, uint32_t rgb)
{
    char line[OMNI_PROTO_MAX_LINE];
    char hexc[16];
    long num[1] = { c->win };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    hex_color(hexc, sizeof(hexc), rgb);
    proto_build_text(line, sizeof(line), "CLEAR", 1, num, hexc);
    return proto_send(c->fd, line);
}

int omni_client_fill(struct omni_client_conn *c, int x, int y, int w, int h,
                     uint32_t rgb)
{
    char line[OMNI_PROTO_MAX_LINE];
    char hexc[16];
    long num[5] = { c->win, x, y, w, h };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    hex_color(hexc, sizeof(hexc), rgb);
    proto_build_text(line, sizeof(line), "FILL", 5, num, hexc);
    return proto_send(c->fd, line);
}

int omni_client_rect(struct omni_client_conn *c, int x, int y, int w, int h,
                     uint32_t rgb)
{
    char line[OMNI_PROTO_MAX_LINE];
    char hexc[16];
    long num[5] = { c->win, x, y, w, h };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    hex_color(hexc, sizeof(hexc), rgb);
    proto_build_text(line, sizeof(line), "RECT", 5, num, hexc);
    return proto_send(c->fd, line);
}

int omni_client_text(struct omni_client_conn *c, int x, int y, const char *s)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[3] = { c->win, x, y };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "TEXT", 3, num, s);
    return proto_send(c->fd, line);
}

int omni_client_textc(struct omni_client_conn *c, int x, int y,
                      uint32_t fg, uint32_t bg, const char *s)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[5] = { c->win, x, y, (long)fg, (long)bg };   /* (OMNI_SEE ok) */
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "TEXTC", 5, num, s);
    return proto_send(c->fd, line);
}

int omni_client_rfill(struct omni_client_conn *c, int x, int y, int w, int h,
                      int radius, uint32_t rgb)
{
    char line[OMNI_PROTO_MAX_LINE];
    char hexc[16];
    long num[6] = { c->win, x, y, w, h, radius };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    hex_color(hexc, sizeof(hexc), rgb);
    proto_build_text(line, sizeof(line), "RFILL", 6, num, hexc);
    return proto_send(c->fd, line);
}

int omni_client_grad(struct omni_client_conn *c, int x, int y, int w, int h,
                     uint32_t from, uint32_t to, int vertical)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[8] = { c->win, x, y, w, h, (long)from, (long)to,   /* (OMNI_SEE ok) */
                    vertical ? 1 : 0 };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "GRAD", 8, num, "");
    return proto_send(c->fd, line);
}

int omni_client_icon(struct omni_client_conn *c, int x, int y, int size,
                     uint32_t rgb, char glyph)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[6] = { c->win, x, y, size, (long)(rgb & 0xffffff),
                    (long)(unsigned char)glyph };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "ICON", 6, num, "");
    return proto_send(c->fd, line);
}

static int client_text_fg(struct omni_client_conn *c, const char *verb,
                          int x, int y, uint32_t fg, const char *s)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[4] = { c->win, x, y, (long)(fg & 0xffffff) };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), verb, 4, num, s);
    return proto_send(c->fd, line);
}

int omni_client_text2(struct omni_client_conn *c, int x, int y, uint32_t fg,
                      const char *s)
{
    return client_text_fg(c, "TEXT2", x, y, fg, s);
}

int omni_client_textt(struct omni_client_conn *c, int x, int y, uint32_t fg,
                      const char *s)
{
    return client_text_fg(c, "TEXTT", x, y, fg, s);
}

int omni_client_title(struct omni_client_conn *c, const char *title)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[1] = { c->win };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "TITLE", 1, num, title ? title : "");
    return proto_send(c->fd, line);
}

int omni_client_want_pointer(struct omni_client_conn *c)
{
    char line[64];
    long num[1] = { c->win };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build(line, sizeof(line), "PTRON", 1, num);
    return proto_send(c->fd, line);
}

int omni_client_ftext(struct omni_client_conn *c, int x, int y, int w, int align,
                      int size, int face, uint32_t fg, const char *s)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[8] = { c->win, x, y, w, align, size, face, (long)(fg & 0xffffff) };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "FTEXT", 8, num, s ? s : "");
    return proto_send(c->fd, line);
}

int omni_client_textt_box(struct omni_client_conn *c, int x, int y, int w, int align,
                          uint32_t fg, const char *s)
{
    /* omni_client_textt's size and baseline (12 px, 8 below y): the line
     * box starts 4 px higher */
    return omni_client_ftext(c, x, y - 4, w, align, 12, 0, fg, s);
}

/* the pixels go through a file in /tmp (memory), one per BLIT: the
 * desktop reads it when it gets to the BLIT line, maybe after more have
 * been sent, and then deletes it */
/* pixels go through a file in /tmp (the server deletes it after reading) */
static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_pixels(struct omni_client_conn *c, const char *verb, int nnum, long *num,
                       int w, int h, const uint32_t *px, int stride)
{
    static unsigned seq;
    char path[64], line[OMNI_PROTO_MAX_LINE];
    int fd, rc = -1;
    size_t row = (size_t)w * sizeof(uint32_t);
    if (c->fd < 0 || c->win <= 0 || w <= 0 || h <= 0 || !px)
        return -1;
    snprintf(path, sizeof(path), "/tmp/.omni-blit-%d-%u", (int)getpid(), seq++);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (stride == w || h == 1) {
        rc = write_all(fd, px, row * (size_t)h);
    } else {
        uint32_t *packed = malloc(row * (size_t)h);
        if (packed) {
            int j;
            for (j = 0; j < h; j++)
                memcpy(packed + (size_t)j * (size_t)w,
                       px + (size_t)j * (size_t)stride, row);
            rc = write_all(fd, packed, row * (size_t)h);
            free(packed);
        }
    }
    close(fd);
    if (rc < 0) {
        unlink(path);
        return -1;
    }
    proto_build_text(line, sizeof(line), verb, nnum, num, path);
    return proto_send(c->fd, line);
}

int omni_client_blit(struct omni_client_conn *c, int x, int y, int w, int h,
                     const uint32_t *px, int stride)
{
    long num[5] = { c->win, x, y, w, h };
    return send_pixels(c, "BLIT", 5, num, w, h, px, stride);
}

int omni_client_blita(struct omni_client_conn *c, int x, int y, int w, int h,
                      const uint32_t *px, int stride)
{
    long num[5] = { c->win, x, y, w, h };
    return send_pixels(c, "BLITA", 5, num, w, h, px, stride);
}

int omni_client_wicon(struct omni_client_conn *c, const uint32_t *px48)
{
    long num[1] = { c->win };
    return send_pixels(c, "WICON", 1, num, 48, 48, px48, 48);
}

int omni_client_glass(struct omni_client_conn *c, int mode)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[2] = { c->win, mode };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "GLASS", 2, num, "");
    return proto_send(c->fd, line);
}

int omni_client_appicon(struct omni_client_conn *c, uint32_t rgb, char glyph)
{
    char line[OMNI_PROTO_MAX_LINE];
    long num[3] = { c->win, (long)(rgb & 0xffffff), (long)(unsigned char)glyph };
    if (c->fd < 0 || c->win <= 0)
        return -1;
    proto_build_text(line, sizeof(line), "APPICON", 3, num, "");
    return proto_send(c->fd, line);
}

int omni_client_wait(struct omni_client_conn *c, int timeout_ms)
{
    struct pollfd pfd;
    if (c->fd < 0)
        return -1;
    pfd.fd = c->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, timeout_ms);
}

int omni_client_poll(struct omni_client_conn *c, struct omni_client_event *e)
{
    char rbuf[OMNI_PROTO_MAX_LINE];
    struct proto_msg m;
    fd_set rfds;
    struct timeval tv = { 0, 0 };

    FD_ZERO(&rfds);
    FD_SET(c->fd, &rfds);
    if (select(c->fd + 1, &rfds, NULL, NULL, &tv) <= 0)
        return 0;

    if (proto_recv(c->fd, rbuf, sizeof(rbuf)) < 0)
        return -1;
    if (rbuf[0] == '\0')
        return 0;
    if (proto_parse(rbuf, &m) < 0)
        return 0;

    memset(e, 0, sizeof(*e));
    if (strcmp(m.verb, "KEY") == 0 && m.n >= 4) {
        e->type = 1;
        e->key = (int)m.num[1];
        e->pressed = (int)m.num[2];
        e->text = (char)(m.num[3] & 0xff);
        return 1;
    }
    if (strcmp(m.verb, "BTN") == 0 && m.n >= 5) {
        e->type = (m.num[3] >= 4 && m.num[3] <= 7) ? 4 : 2;    /* wheel */
        e->x = (int)m.num[1];
        e->y = (int)m.num[2];
        e->key = (int)m.num[3];
        e->pressed = (int)m.num[4];
        return 1;
    }
    if (strcmp(m.verb, "PTR") == 0 && m.n >= 3) {
        e->type = 5;
        e->x = (int)m.num[1];
        e->y = (int)m.num[2];
        return 1;
    }
    if (strcmp(m.verb, "CLOSE") == 0) {
        e->type = 3;
        return 1;
    }
    if (strcmp(m.verb, "BYE") == 0)
        return -1;

    /* unknown server message: keep looking */
    return 0;
}
