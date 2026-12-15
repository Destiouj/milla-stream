/* Fast integer BT.601 YUV420 -> Mac RGB555 (16-bit) & xRGB8888 (32-bit) blitter. */
#include "vid_blit.h"

#include <stdbool.h>

static bool g_blit_ready = false;
static int32_t g_y_tab[256];
static int32_t g_cr_r[256];
static int32_t g_cr_g[256];
static int32_t g_cb_g[256];
static int32_t g_cb_b[256];

/* Clamped byte table indexed by (val + 384) for [-384, +639] -> [0, 255] */
static uint8_t g_clip8[1024];
static uint16_t g_clip5_r[1024]; /* (c >> 3) << 10 */
static uint16_t g_clip5_g[1024]; /* (c >> 3) << 5 */
static uint16_t g_clip5_b[1024]; /* (c >> 3) */

enum { kClipOff = 384 };

void vid_blit_init(void)
{
    if (g_blit_ready)
        return;
    for (int i = 0; i < 256; i++) {
        g_y_tab[i] = (i - 16) * 298 + 128;
        g_cr_r[i] = (i - 128) * 409;
        g_cr_g[i] = (i - 128) * (-208);
        g_cb_g[i] = (i - 128) * (-100);
        g_cb_b[i] = (i - 128) * 516;
    }
    for (int i = 0; i < 1024; i++) {
        int v = i - kClipOff;
        if (v < 0)
            v = 0;
        else if (v > 255)
            v = 255;
        g_clip8[i] = (uint8_t)v;
        uint16_t c5 = (uint16_t)(v >> 3);
        g_clip5_r[i] = (uint16_t)(c5 << 10);
        g_clip5_g[i] = (uint16_t)(c5 << 5);
        g_clip5_b[i] = c5;
    }
    g_blit_ready = true;
}

void vid_blit_rgb16(const VidFrame *f, uint16_t *dst, int dst_stride_bytes, int dst_w, int dst_h)
{
    if (!f || !f->y || !f->u || !f->v || !dst || dst_w <= 0 || dst_h <= 0 || f->width <= 0 || f->height <= 0)
        return;
    if (!g_blit_ready)
        vid_blit_init();

    int dst_step = dst_stride_bytes >> 1;

    /* Fast 1:1 2x2 unrolled path (no scaling, shared chroma for 4 pixels) */
    if (dst_w == f->width && dst_h == f->height) {
        int w2 = dst_w & ~1;
        int h2 = dst_h & ~1;
        for (int y = 0; y < h2; y += 2) {
            const uint8_t *y0 = f->y + y * f->y_stride;
            const uint8_t *y1 = y0 + f->y_stride;
            const uint8_t *up = f->u + (y >> 1) * f->uv_stride;
            const uint8_t *vp = f->v + (y >> 1) * f->uv_stride;
            uint16_t *d0 = dst + y * dst_step;
            uint16_t *d1 = d0 + dst_step;

            for (int x = 0; x < w2; x += 2) {
                int cb = up[x >> 1];
                int cr = vp[x >> 1];
                int dr = g_cr_r[cr];
                int dg = g_cb_g[cb] + g_cr_g[cr];
                int db = g_cb_b[cb];

                int ya = g_y_tab[y0[x]];
                d0[x] = (uint16_t)(g_clip5_r[((ya + dr) >> 8) + kClipOff] | g_clip5_g[((ya + dg) >> 8) + kClipOff] |
                                   g_clip5_b[((ya + db) >> 8) + kClipOff]);

                int yb = g_y_tab[y0[x + 1]];
                d0[x + 1] =
                    (uint16_t)(g_clip5_r[((yb + dr) >> 8) + kClipOff] | g_clip5_g[((yb + dg) >> 8) + kClipOff] |
                               g_clip5_b[((yb + db) >> 8) + kClipOff]);

                int yc = g_y_tab[y1[x]];
                d1[x] = (uint16_t)(g_clip5_r[((yc + dr) >> 8) + kClipOff] | g_clip5_g[((yc + dg) >> 8) + kClipOff] |
                                   g_clip5_b[((yc + db) >> 8) + kClipOff]);

                int yd = g_y_tab[y1[x + 1]];
                d1[x + 1] =
                    (uint16_t)(g_clip5_r[((yd + dr) >> 8) + kClipOff] | g_clip5_g[((yd + dg) >> 8) + kClipOff] |
                               g_clip5_b[((yd + db) >> 8) + kClipOff]);
            }
        }
        return;
    }

    /* Fast nearest-neighbor scaled path */
    uint32_t x_step = ((uint32_t)f->width << 16) / (uint32_t)dst_w;
    uint32_t y_step = ((uint32_t)f->height << 16) / (uint32_t)dst_h;
    uint32_t sy_fp = 0;
    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= f->height)
            sy = f->height - 1;
        const uint8_t *yp = f->y + sy * f->y_stride;
        const uint8_t *up = f->u + (sy >> 1) * f->uv_stride;
        const uint8_t *vp = f->v + (sy >> 1) * f->uv_stride;
        uint16_t *dp = dst + y * dst_step;
        uint32_t sx_fp = 0;
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(sx_fp >> 16);
            int cb = up[sx >> 1];
            int cr = vp[sx >> 1];
            int yv = g_y_tab[yp[sx]];
            dp[x] = (uint16_t)(g_clip5_r[((yv + g_cr_r[cr]) >> 8) + kClipOff] |
                               g_clip5_g[((yv + g_cb_g[cb] + g_cr_g[cr]) >> 8) + kClipOff] |
                               g_clip5_b[((yv + g_cb_b[cb]) >> 8) + kClipOff]);
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }
}

void vid_blit_rgb32(const VidFrame *f, uint32_t *dst, int dst_stride_bytes, int dst_w, int dst_h)
{
    if (!f || !f->y || !f->u || !f->v || !dst || dst_w <= 0 || dst_h <= 0 || f->width <= 0 || f->height <= 0)
        return;
    if (!g_blit_ready)
        vid_blit_init();

    int dst_step = dst_stride_bytes >> 2;

    if (dst_w == f->width && dst_h == f->height) {
        int w2 = dst_w & ~1;
        int h2 = dst_h & ~1;
        for (int y = 0; y < h2; y += 2) {
            const uint8_t *y0 = f->y + y * f->y_stride;
            const uint8_t *y1 = y0 + f->y_stride;
            const uint8_t *up = f->u + (y >> 1) * f->uv_stride;
            const uint8_t *vp = f->v + (y >> 1) * f->uv_stride;
            uint32_t *d0 = dst + y * dst_step;
            uint32_t *d1 = d0 + dst_step;

            for (int x = 0; x < w2; x += 2) {
                int cb = up[x >> 1];
                int cr = vp[x >> 1];
                int dr = g_cr_r[cr];
                int dg = g_cb_g[cb] + g_cr_g[cr];
                int db = g_cb_b[cb];

                int ya = g_y_tab[y0[x]];
                d0[x] = ((uint32_t)g_clip8[((ya + dr) >> 8) + kClipOff] << 16) |
                        ((uint32_t)g_clip8[((ya + dg) >> 8) + kClipOff] << 8) |
                        (uint32_t)g_clip8[((ya + db) >> 8) + kClipOff];

                int yb = g_y_tab[y0[x + 1]];
                d0[x + 1] = ((uint32_t)g_clip8[((yb + dr) >> 8) + kClipOff] << 16) |
                            ((uint32_t)g_clip8[((yb + dg) >> 8) + kClipOff] << 8) |
                            (uint32_t)g_clip8[((yb + db) >> 8) + kClipOff];

                int yc = g_y_tab[y1[x]];
                d1[x] = ((uint32_t)g_clip8[((yc + dr) >> 8) + kClipOff] << 16) |
                        ((uint32_t)g_clip8[((yc + dg) >> 8) + kClipOff] << 8) |
                        (uint32_t)g_clip8[((yc + db) >> 8) + kClipOff];

                int yd = g_y_tab[y1[x + 1]];
                d1[x + 1] = ((uint32_t)g_clip8[((yd + dr) >> 8) + kClipOff] << 16) |
                            ((uint32_t)g_clip8[((yd + dg) >> 8) + kClipOff] << 8) |
                            (uint32_t)g_clip8[((yd + db) >> 8) + kClipOff];
            }
        }
        return;
    }

    uint32_t x_step = ((uint32_t)f->width << 16) / (uint32_t)dst_w;
    uint32_t y_step = ((uint32_t)f->height << 16) / (uint32_t)dst_h;
    uint32_t sy_fp = 0;
    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= f->height)
            sy = f->height - 1;
        const uint8_t *yp = f->y + sy * f->y_stride;
        const uint8_t *up = f->u + (sy >> 1) * f->uv_stride;
        const uint8_t *vp = f->v + (sy >> 1) * f->uv_stride;
        uint32_t *dp = dst + y * dst_step;
        uint32_t sx_fp = 0;
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(sx_fp >> 16);
            int cb = up[sx >> 1];
            int cr = vp[sx >> 1];
            int yv = g_y_tab[yp[sx]];
            dp[x] = ((uint32_t)g_clip8[((yv + g_cr_r[cr]) >> 8) + kClipOff] << 16) |
                    ((uint32_t)g_clip8[((yv + g_cb_g[cb] + g_cr_g[cr]) >> 8) + kClipOff] << 8) |
                    (uint32_t)g_clip8[((yv + g_cb_b[cb]) >> 8) + kClipOff];
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }
}
