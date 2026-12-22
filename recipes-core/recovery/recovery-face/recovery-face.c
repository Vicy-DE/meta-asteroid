/*
 * recovery-face: draws the screen of the Wi-Fi recovery in the initramfs.
 *
 * Two rings of dashes in the style of charger-face: the outer one fills with
 * the download, the inner one with the write to the flash. In the middle are
 * the AsteroidOS logo, "Recovery", the name and the password of the Wi-Fi and
 * a status line.
 *
 *   recovery-face [-a angle] < events
 *       Draws into /dev/fb0 (16, 24 or 32 bits per pixel). It keeps running
 *       with the last picture when the events end, until it is killed:
 *       Qualcomm's mdss removes the picture of a process that closes the
 *       framebuffer.
 *   recovery-face -o file.ppm [-s WxH] < events
 *       Writes the picture after the last event as a PPM image, for previews.
 *
 * Events, one per line; anything else is ignored:
 *   ssid TEXT, pass TEXT, status TEXT
 *   state idle|connected|busy|verify|done|error
 *   download 0..100, write 0..100
 *   shift N     moves the picture to position N against burn-in and always
 *               draws it, also after the display was blanked. The picture
 *               also moves by itself every 30 s.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "asteroid-logo.h"
#include "roboto-ascii.h"

#define DRAW_MS 100    /* shortest time between two pictures */
#define SHIFT_MS 30000 /* the picture moves by itself after this time */

/* All sizes are fractions of the shorter side of the screen.
 *
 * Dashes and outer ring as in charger-face, which has them from the
 * watchfaces: segmentAmount, gap, arcStrokeWidth and radius in
 * 003-alternative-digital-2.qml of asteroid-launcher. */
#define SEGMENTS 48
#define PITCH (360.0f / SEGMENTS)
#define DASH (PITCH - 6.0f)
#define OUTER_R 0.435f
#define OUTER_W 0.05f
#define INNER_R 0.367f
#define INNER_W 0.034f
#define SHIFT 0.04f  /* how far the picture moves; the ring stays on screen */
#define TEXT_R 0.33f /* texts stay within this radius */

typedef unsigned char rgb_t[3];

static const rgb_t white = { 0xff, 0xff, 0xff };
static const rgb_t grey = { 0xb4, 0xb4, 0xb4 };
static const rgb_t green = { 0x49, 0xe6, 0x0c };  /* battery ring */
static const rgb_t orange = { 0xe5, 0x7c, 0x21 }; /* from the logo */
static const rgb_t red = { 0xff, 0x00, 0x00 };    /* battery ring */
static const rgb_t light_red = { 0xff, 0x50, 0x46 };
#define UNLIT 0.28f /* brightness of the dashes that are not lit */

enum state { IDLE, CONNECTED, BUSY, VERIFY, DONE, ERROR, STATES };
static const char *const state_names[STATES] = {
    "idle", "connected", "busy", "verify", "done", "error",
};

struct face {
    char ssid[64], pass[64], status[96];
    enum state state;
    int download, write;
    unsigned shift;
};

/* ---- events ---- */

/* A whole decimal number up to max, otherwise -1. */
static long number(const char *s, long max)
{
    long n = 0;
    if (!*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        n = n * 10 + (*s - '0');
        if (n > max)
            return -1;
    }
    return n;
}

/* Copies the text; what is not printable ASCII becomes one '?' for each
 * character of UTF-8. Returns whether the text changed. */
static int set_text(char *dst, size_t size, const char *src)
{
    char buf[128];
    size_t n = 0;
    for (; *src && n + 1 < size && n + 1 < sizeof(buf); src++) {
        unsigned char c = *src;
        if (c >= 0x80 && c < 0xc0)
            continue;
        buf[n++] = c >= ROBOTO_FIRST && c <= ROBOTO_LAST ? c : '?';
    }
    buf[n] = 0;
    if (!strcmp(dst, buf))
        return 0;
    memcpy(dst, buf, n + 1);
    return 1;
}

static int set_int(int *dst, long value)
{
    if (value < 0 || *dst == value)
        return 0;
    *dst = value;
    return 1;
}

/* Handles one line. Returns 1 if the picture has to be drawn, 2 if it was
 * moved as well. */
static int event(struct face *f, char *line)
{
    size_t len = strlen(line);
    if (len && line[len - 1] == '\r')
        line[--len] = 0;
    char *arg = strchr(line, ' ');
    if (arg)
        *arg++ = 0;
    else
        arg = line + len;

    if (!strcmp(line, "ssid"))
        return set_text(f->ssid, sizeof(f->ssid), arg);
    if (!strcmp(line, "pass"))
        return set_text(f->pass, sizeof(f->pass), arg);
    if (!strcmp(line, "status"))
        return set_text(f->status, sizeof(f->status), arg);
    if (!strcmp(line, "download"))
        return set_int(&f->download, number(arg, 100));
    if (!strcmp(line, "write"))
        return set_int(&f->write, number(arg, 100));
    if (!strcmp(line, "shift")) {
        long n = number(arg, 99999999);
        if (n < 0)
            return 0;
        f->shift = n;
        return 2;
    }
    if (!strcmp(line, "state"))
        for (int i = 0; i < STATES; i++)
            if (!strcmp(arg, state_names[i])) {
                int changed = f->state != (enum state)i;
                f->state = i;
                return changed;
            }
    return 0;
}

/* Collects lines from pieces of input; the end of a long line is dropped. */
struct reader {
    char line[256];
    size_t len;
};

static int feed(struct reader *r, struct face *f, const char *buf, size_t n)
{
    int result = 0;
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            r->line[r->len] = 0;
            result |= event(f, r->line);
            r->len = 0;
        } else if (r->len + 1 < sizeof(r->line)) {
            r->line[r->len++] = buf[i] ? buf[i] : '?';
        }
    }
    return result;
}

/* ---- drawing ---- */

/* The picture in layers that do not depend on the position: the middle, and
 * for each pixel of the rings the dash and how much of the pixel it covers.
 * Dashes 0 to 47 are the outer ring, 48 to 95 the inner one. */
struct canvas {
    int w, h;
    float m;
    float *cov;               /* coverage: h rows of w + 1 values */
    unsigned char *mid;       /* w x h RGB */
    unsigned char *ring;      /* w x h coverage */
    unsigned char *ring_dash; /* w x h */
    struct face drawn;        /* what mid shows */
    int valid;
};

static float clamp01(float v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

/* Adds the edge (x0, y0)-(x1, y1) to the coverage buffer. Every pixel gets
 * the change of the area to the right of the edge, which fill() sums up
 * along the row. */
static void edge(struct canvas *c, float x0, float y0, float x1, float y1)
{
    float sign = 1;
    if (y0 == y1)
        return;
    if (y0 > y1) {
        float t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
        sign = -1;
    }
    float slope = (x1 - x0) / (y1 - y0);
    for (int y = y0 < 0 ? 0 : (int)y0; y < c->h && y < y1; y++) {
        float top = y0 > y ? y0 : y, bottom = y1 < y + 1 ? y1 : y + 1;
        float *row = c->cov + (size_t)y * (c->w + 1);
        /* One sample per quarter of a pixel, down or along the row. */
        float along = fabsf(slope) * (bottom - top) * 4;
        int n = along < 4 ? 4 : along > 64 ? 64 : (int)along + 1;
        for (int k = 0; k < n; k++) {
            float yy = top + (bottom - top) * (k + 0.5f) / n;
            float x = x0 + (yy - y0) * slope, d = sign * (bottom - top) / n;
            if (x < 0)
                x = 0;
            if (x >= c->w)
                continue;
            int i = (int)x;
            row[i] += d * (i + 1 - x);
            row[i + 1] += d * (x - i);
        }
    }
}

/* Paints the area inside the edges, which lies between the rows y0 and y1,
 * into the middle layer and clears the coverage buffer. Areas are added up,
 * so that those with a common edge join without a seam. */
static void fill(struct canvas *c, float y0, float y1, const rgb_t rgb)
{
    int first = y0 < 1 ? 0 : (int)y0 - 1;
    int last = y1 + 2 > c->h ? c->h : (int)y1 + 2;
    for (int y = first; y < last; y++) {
        float *row = c->cov + (size_t)y * (c->w + 1), sum = 0;
        unsigned char *px = c->mid + (size_t)y * c->w * 3;
        for (int x = 0; x < c->w; x++, px += 3) {
            sum += row[x];
            float a = clamp01(fabsf(sum));
            if (a > 0.002f)
                for (int k = 0; k < 3; k++) {
                    int v = px[k] + (int)(rgb[k] * a + 0.5f);
                    px[k] = v > 255 ? 255 : v;
                }
        }
        memset(row, 0, (c->w + 1) * sizeof(*row));
    }
}

static float text_width(const char *t)
{
    float x = 0;
    for (; *t; t++)
        x += roboto[*t - ROBOTO_FIRST].advance;
    return x / ROBOTO_CAP_HEIGHT;
}

/* How wide a line of text at y may be: as wide as the round area is between
 * the highest and the lowest point of the line, including what reaches above
 * the capitals and below the base line. All in units of m. */
static float line_room(float y, float height)
{
    float up = fabsf(y - height * 0.6f), down = fabsf(y + height * 0.8f);
    float far = up > down ? up : down;
    return 2 * sqrtf(TEXT_R * TEXT_R - far * far);
}

/* Draws the text centred, with its capitals of the given height around the
 * line y below the centre. A text that is too wide for the round area gets
 * smaller, down to the height least, and is then cut. All in units of m. */
static void text(struct canvas *c, const char *t, float y, float height,
                 float least, const rgb_t rgb)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", t);
    size_t len = strlen(buf);

    float room = line_room(y, height), width = text_width(buf);
    if (width * height > room)
        height = room / width > least ? room / width : least;
    while (width * height > room && len) {
        len--;
        while (len && buf[len - 1] == ' ')
            len--;
        strcpy(buf + len, "...");
        width = text_width(buf);
    }

    float s = height * c->m / ROBOTO_CAP_HEIGHT;
    float x = c->w / 2.0f - width * height * c->m / 2;
    float base = roundf(c->h / 2.0f + (y + height / 2) * c->m);
    for (const char *p = buf; *p; p++) {
        int g = *p - ROBOTO_FIRST;
        for (int i = 0; i < roboto[g].curves; i++) {
            const short *q = roboto[g].curve[i];
            float px = q[0], py = q[1];
            /* Straight lines have the control point in the middle. */
            int line = abs(2 * q[2] - q[0] - q[4]) <= 1 &&
                       abs(2 * q[3] - q[1] - q[5]) <= 1;
            int steps = line ? 1 : 6;
            for (int k = 1; k <= steps; k++) {
                float u = (float)k / steps, v = 1 - u;
                float qx = v * v * q[0] + 2 * u * v * q[2] + u * u * q[4];
                float qy = v * v * q[1] + 2 * u * v * q[3] + u * u * q[5];
                edge(c, x + px * s, base - py * s, x + qx * s, base - qy * s);
                px = qx;
                py = qy;
            }
        }
        x += roboto[g].advance * s;
    }
    fill(c, base - height * c->m * 1.3f, base + height * c->m * 0.5f, rgb);
}

/* The status: one line, or two smaller ones if it is too long for that. */
static void draw_status(struct canvas *c, const char *t, const rgb_t rgb)
{
    const float one = 0.192f, first = 0.187f, second = 0.246f;
    const float height = 0.042f, small = 0.036f;
    char buf[sizeof(((struct face *)0)->status)];
    char *split = NULL;

    snprintf(buf, sizeof(buf), "%s", t);
    if (text_width(buf) * small > line_room(one, height))
        for (char *p = strchr(buf, ' '); p; p = strchr(p + 1, ' ')) {
            *p = 0;
            if (text_width(buf) * small <= line_room(first, small))
                split = p;
            *p = ' ';
        }
    if (split && split > buf) {
        *split = 0;
        text(c, buf, first, small, small, rgb);
        text(c, split + 1, second, small, small, rgb);
    } else {
        text(c, buf, one, height, small, rgb);
    }
}

/* The logo, centred at y; its size is rounded so that the corners of the
 * squares lie on whole pixels. */
static void draw_logo(struct canvas *c, float y, float size)
{
    float half = roundf(size * c->m * LOGO_HALF / LOGO_SIZE);
    if (half < 1)
        half = 1;
    float s = half / LOGO_HALF;
    float left = c->w / 2 - s * LOGO_SIZE / 2;
    float top = roundf(c->h / 2 + y * c->m) - s * LOGO_SIZE / 2;
    for (size_t i = 0; i < sizeof(logo) / sizeof(logo[0]); i++) {
        float x = left + logo[i].x * s, yy = top + logo[i].y * s;
        edge(c, x, yy - half, x - half, yy);
        edge(c, x - half, yy, x, yy + half);
        edge(c, x, yy + half, x + half, yy);
        edge(c, x + half, yy, x, yy - half);
        fill(c, yy - half, yy + half, logo[i].rgb);
    }
}

/* Draws the middle again if something in it changed. */
static void draw_middle(struct canvas *c, const struct face *f)
{
    if (c->valid && c->drawn.state == f->state &&
        !strcmp(c->drawn.ssid, f->ssid) && !strcmp(c->drawn.pass, f->pass) &&
        !strcmp(c->drawn.status, f->status))
        return;
    c->drawn = *f;
    c->valid = 1;

    const char *title = "Recovery";
    const unsigned char *title_rgb = white, *status_rgb = white;
    if (f->state == DONE) {
        title = "Recovery done";
        title_rgb = status_rgb = green;
    } else if (f->state == ERROR) {
        title = "Recovery failed";
        title_rgb = status_rgb = light_red;
    } else if (f->state == IDLE) {
        status_rgb = grey;
    }

    memset(c->mid, 0, (size_t)c->w * c->h * 3);
    draw_logo(c, -0.224f, 0.17f);
    text(c, title, -0.094f, 0.050f, 0.036f, title_rgb);
    text(c, f->ssid, 0.002f, 0.060f, 0.036f, white);
    text(c, f->pass, 0.100f, 0.060f, 0.036f, white);
    draw_status(c, f->status, status_rgb);
}

/* Fills the layers of the ring. Dashes begin at the top, clockwise. */
static void draw_rings(struct canvas *c)
{
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) {
            float px = x + 0.5f - c->w / 2.0f, py = y + 0.5f - c->h / 2.0f;
            float r = sqrtf(px * px + py * py), m = c->m;
            float outer = OUTER_W / 2 * m + 0.5f - fabsf(r - OUTER_R * m);
            float inner = INNER_W / 2 * m + 0.5f - fabsf(r - INNER_R * m);
            float ra = clamp01(outer > inner ? outer : inner);
            if (ra <= 0)
                continue;
            /* degrees clockwise from the top, and the nearest dash */
            float deg = atan2f(px, -py) * 180 / (float)M_PI;
            float pos = (deg - DASH / 2) / PITCH;
            int near = (int)floorf(pos + 0.5f);
            float off = fabsf(pos - near) * PITCH;
            float da = clamp01((DASH / 2 - off) * (float)M_PI / 180 * r + 0.5f);
            size_t i = (size_t)y * c->w + x;
            c->ring[i] = (unsigned char)(ra * da * 255 + 0.5f);
            c->ring_dash[i] = (near + SEGMENTS) % SEGMENTS +
                              (outer > inner ? 0 : SEGMENTS);
        }
}

static void canvas_free(struct canvas *c)
{
    free(c->cov);
    free(c->mid);
    free(c->ring);
    free(c->ring_dash);
}

static int canvas_init(struct canvas *c, int w, int h)
{
    size_t n = (size_t)w * h;
    memset(c, 0, sizeof(*c));
    c->w = w;
    c->h = h;
    c->m = w < h ? w : h;
    c->cov = calloc(n + h, sizeof(*c->cov));
    c->mid = calloc(n, 3);
    c->ring = calloc(n, 1);
    c->ring_dash = calloc(n, 1);
    if (!c->cov || !c->mid || !c->ring || !c->ring_dash) {
        canvas_free(c);
        return -1;
    }
    draw_rings(c);
    return 0;
}

/* The colours of all dashes. In the end, good or bad, both rings are full. */
static void dash_colors(const struct face *f, rgb_t *dash)
{
    int level[2] = { f->download, f->write };
    const unsigned char *rgb[2] = { green, orange };
    if (f->state == DONE || f->state == ERROR) {
        level[0] = level[1] = 100;
        rgb[0] = rgb[1] = f->state == DONE ? green : red;
    }
    for (int i = 0; i < 2 * SEGMENTS; i++) {
        int ring = i / SEGMENTS;
        int lit = i % SEGMENTS * 100 < level[ring] * SEGMENTS;
        for (int k = 0; k < 3; k++)
            dash[i][k] = (unsigned char)(rgb[ring][k] * (lit ? 1 : UNLIT));
    }
}

/* Position n: starts in the centre and wanders over the whole circle, a few
 * pixels at a time. Whole pixels, because the layers are only moved. */
static void offset(const struct canvas *c, unsigned n, int *dx, int *dy)
{
    double at = SHIFT * c->m * sin(n * 0.17), angle = n * 0.2137;
    *dx = (int)(at * cos(angle));
    *dy = (int)(at * sin(angle));
}

/* Row y of the picture moved by (dx, dy) as RGB. */
static void compose(const struct canvas *c, rgb_t *dash, int dx, int dy, int y,
                    unsigned char *out)
{
    memset(out, 0, (size_t)c->w * 3);
    y -= dy;
    if (y < 0 || y >= c->h)
        return;
    int from = dx > 0 ? dx : 0, to = dx < 0 ? c->w + dx : c->w;
    size_t i = (size_t)y * c->w + from - dx;
    out += (size_t)from * 3;
    for (int x = from; x < to; x++, i++, out += 3) {
        unsigned a = c->ring[i];
        const unsigned char *p = a ? dash[c->ring_dash[i]] : &c->mid[i * 3];
        if (!a)
            a = 255;
        out[0] = p[0] * a / 255;
        out[1] = p[1] * a / 255;
        out[2] = p[2] * a / 255;
    }
}

/* The whole picture as RGB. */
static void render(struct canvas *c, const struct face *f, unsigned char *img)
{
    rgb_t dash[2 * SEGMENTS];
    int dx, dy;
    draw_middle(c, f);
    dash_colors(f, dash);
    offset(c, f->shift, &dx, &dy);
    for (int y = 0; y < c->h; y++)
        compose(c, dash, dx, dy, y, img + (size_t)y * c->w * 3);
}

static int write_ppm(const char *path, const unsigned char *img, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return 1;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    size_t n = (size_t)w * h, done = fwrite(img, 3, n, f);
    if (fclose(f) || done != n) {
        perror(path);
        return 1;
    }
    return 0;
}

/* ---- framebuffer ---- */

struct screen {
    int fd, angle;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    unsigned char *fb, *row;
    uint32_t lut[3][256], opaque; /* pixel values of the colour channels */
};

static uint32_t channel(const struct fb_bitfield *b, unsigned v)
{
    if (!b->length || b->length > 16 || b->offset > 31)
        return 0;
    return (uint32_t)(v * ((1u << b->length) - 1) / 255) << b->offset;
}

static int screen_open(struct screen *s, const char *path)
{
    s->fd = open(path, O_RDWR | O_CLOEXEC);
    if (s->fd < 0 || ioctl(s->fd, FBIOGET_VSCREENINFO, &s->vi) ||
        ioctl(s->fd, FBIOGET_FSCREENINFO, &s->fi)) {
        perror(path);
        return -1;
    }
    int bpp = s->vi.bits_per_pixel / 8;
    if (bpp < 2 || bpp > 4 || !s->vi.xres || !s->vi.yres ||
        s->vi.xres > 4096 || s->vi.yres > 4096 ||
        s->fi.line_length < (s->vi.xoffset + s->vi.xres) * bpp ||
        (uint64_t)(s->vi.yoffset + s->vi.yres) * s->fi.line_length >
            s->fi.smem_len) {
        fprintf(stderr, "%s: unsupported format\n", path);
        return -1;
    }
    for (unsigned v = 0; v < 256; v++) {
        s->lut[0][v] = channel(&s->vi.red, v);
        s->lut[1][v] = channel(&s->vi.green, v);
        s->lut[2][v] = channel(&s->vi.blue, v);
    }
    s->opaque = channel(&s->vi.transp, 255);
    s->row = malloc((size_t)s->vi.xres * 4);
    s->fb = mmap(NULL, s->fi.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED,
                 s->fd, 0);
    if (!s->row || s->fb == MAP_FAILED) {
        perror(path);
        return -1;
    }
    return 0;
}

/* Copies the image into the visible part of the framebuffer, rotated. The
 * image is yres x xres pixels for 90 and 270 degrees. */
static void show(struct screen *s, const unsigned char *img)
{
    static int failed;
    int w = s->vi.xres, h = s->vi.yres, bpp = s->vi.bits_per_pixel / 8;

    for (int y = 0; y < h; y++) {
        /* first pixel of the row in the image, and the way to the next one */
        const unsigned char *p = img;
        ptrdiff_t next;
        switch (s->angle) {
        case 90: p += ((size_t)(w - 1) * h + y) * 3; next = -3 * h; break;
        case 180: p += ((size_t)(h - y) * w - 1) * 3; next = -3; break;
        case 270: p += (size_t)(h - 1 - y) * 3; next = 3 * h; break;
        default: p += (size_t)y * w * 3; next = 3; break;
        }
        unsigned char *out = s->row;
        for (int x = 0; x < w; x++, out += bpp) {
            const unsigned char *q = p + x * next;
            uint32_t v = s->lut[0][q[0]] | s->lut[1][q[1]] | s->lut[2][q[2]] |
                         s->opaque;
            if (bpp == 4) {
                memcpy(out, &v, 4);
            } else if (bpp == 2) {
                uint16_t v16 = v;
                memcpy(out, &v16, 2);
            } else {
                out[0] = v;
                out[1] = v >> 8;
                out[2] = v >> 16;
            }
        }
        memcpy(s->fb + (size_t)(y + s->vi.yoffset) * s->fi.line_length +
                   (size_t)s->vi.xoffset * bpp, s->row, (size_t)w * bpp);
    }
    /* Some drivers only show what was written after a pan. */
    if (ioctl(s->fd, FBIOPAN_DISPLAY, &s->vi) && !failed++)
        perror("FBIOPAN_DISPLAY");
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Waits for events and draws, for ever. */
static void run(struct screen *s, struct canvas *c, struct face *f,
                unsigned char *img)
{
    struct reader r = { .len = 0 };
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    int64_t now = now_ms(), drawn_at = now - DRAW_MS, shift_at = now + SHIFT_MS;
    int dirty = 1, ended = 0;
    char buf[4096];

    for (;;) {
        int64_t wait = shift_at - now;
        if (dirty && drawn_at + DRAW_MS - now < wait)
            wait = drawn_at + DRAW_MS - now;
        if (wait < 0)
            wait = 0;
        if (ended) {
            /* Nobody has the pipe open, and poll() would not wait. Look now
             * and then whether somebody writes again. */
            poll(NULL, 0, wait > 250 ? 250 : (int)wait);
            wait = 0;
        }
        p.revents = 0;
        if (poll(&p, 1, (int)wait) > 0) {
            ssize_t n = 0;
            if (p.revents & POLLIN)
                n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                int what = feed(&r, f, buf, n);
                dirty |= what;
                if (what & 2)
                    shift_at = now_ms() + SHIFT_MS;
            }
            ended = n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN);
        }
        now = now_ms();
        if (now >= shift_at) {
            f->shift++;
            shift_at = now + SHIFT_MS;
            dirty = 1;
        }
        if (dirty && now - drawn_at >= DRAW_MS) {
            render(c, f, img);
            show(s, img);
            drawn_at = now_ms();
            dirty = 0;
        }
    }
}

#ifndef NO_MAIN
int main(int argc, char **argv)
{
    const char *out = NULL;
    int w = 416, h = 416, opt;
    static struct screen s;
    static struct canvas c;
    static struct face f;

    while ((opt = getopt(argc, argv, "o:s:a:")) != -1) {
        switch (opt) {
        case 'o': out = optarg; break;
        case 's':
            if (sscanf(optarg, "%dx%d", &w, &h) != 2 || w < 1 || h < 1 ||
                w > 4096 || h > 4096)
                return 2;
            break;
        case 'a': s.angle = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-a 0|90|180|270] < events\n"
                    "       %s -o file.ppm [-s WxH] < events\n", argv[0], argv[0]);
            return 2;
        }
    }

    if (!out) {
        if (screen_open(&s, "/dev/fb0"))
            return 1;
        int turned = s.angle == 90 || s.angle == 270;
        w = turned ? s.vi.yres : s.vi.xres;
        h = turned ? s.vi.xres : s.vi.yres;
    }
    unsigned char *img = malloc((size_t)w * h * 3);
    if (!img || canvas_init(&c, w, h)) {
        fprintf(stderr, "out of memory\n");
        free(img);
        return 1;
    }
    if (!out)
        run(&s, &c, &f, img);

    struct reader r = { .len = 0 };
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0)
        feed(&r, &f, buf, n);
    render(&c, &f, img);
    int ret = write_ppm(out, img, w, h);
    canvas_free(&c);
    free(img);
    return ret;
}
#endif
