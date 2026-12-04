/* DXT1/BC1 encoder: decode a DDS texture (RGBA32 or DXT1) to 8-bit RGBA,
 * halve by 2x2 box average, encode as a DXT1 body.
 * Ported from tools/predator_map.py (pure integer pipeline). */
#include "fci_predator_common.h"
#include <string.h>
#include <stdlib.h>

/* --- 565 helpers --- */
static int to565_r(int v) { return (v * 31 + 127) / 255; }
static int to565_g(int v) { return (v * 63 + 127) / 255; }
static int to565_b(int v) { return (v * 31 + 127) / 255; }

static int expand565_r(int c)
{
    int v = c >> 11 & 0x1F;
    return (v << 3) | (v >> 2);
}
static int expand565_g(int c)
{
    int v = c >> 5 & 0x3F;
    return (v << 2) | (v >> 4);
}
static int expand565_b(int c)
{
    int v = c & 0x1F;
    return (v << 3) | (v >> 2);
}

/* --- decode a single DXT1 block to 16 RGBA pixels --- */
static void decode_bc1_block(const uint8_t *blk, int *r, int *g, int *b)
{
    int c0 = blk[0] | (blk[1] << 8);
    int c1 = blk[2] | (blk[3] << 8);
    int e0r = expand565_r(c0), e0g = expand565_g(c0), e0b = expand565_b(c0);
    int e1r = expand565_r(c1), e1g = expand565_g(c1), e1b = expand565_b(c1);
    int pal_r[4], pal_g[4], pal_b[4];
    if (c0 != c1) {
        pal_r[0] = e0r;
        pal_g[0] = e0g;
        pal_b[0] = e0b;
        pal_r[1] = e1r;
        pal_g[1] = e1g;
        pal_b[1] = e1b;
        pal_r[2] = (2 * e0r + e1r) / 3;
        pal_g[2] = (2 * e0g + e1g) / 3;
        pal_b[2] = (2 * e0b + e1b) / 3;
        pal_r[3] = (e0r + 2 * e1r) / 3;
        pal_g[3] = (e0g + 2 * e1g) / 3;
        pal_b[3] = (e0b + 2 * e1b) / 3;
    } else {
        pal_r[0] = pal_r[1] = pal_r[2] = e0r;
        pal_g[0] = pal_g[1] = pal_g[2] = e0g;
        pal_b[0] = pal_b[1] = pal_b[2] = e0b;
        pal_r[3] = pal_g[3] = pal_b[3] = 0;
    }
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            int idx = blk[4 + y] >> (2 * x) & 3;
            int i = y * 4 + x;
            r[i] = pal_r[idx];
            g[i] = pal_g[idx];
            b[i] = pal_b[idx];
        }
    }
}

/* --- decode a DDS file to 8-bit RGBA --- */
static int decode_dds(const uint8_t *dds, size_t dds_len, int *w, int *h, uint8_t *px, size_t px_cap)
{
    if (dds_len < 128 || memcmp(dds, "DDS ", 4) != 0)
        return -1;
    int tw = (int)fci_pred_u32le(dds + 12);
    int th = (int)fci_pred_u32le(dds + 16);
    if (tw == 0 || th == 0)
        return -1;
    uint32_t flags = fci_pred_u32le(dds + 80);
    size_t need = (size_t)tw * th * 4;
    if (need > px_cap)
        return -1;

    if (flags & 0x4) {
        /* DXT1 compressed */
        if (dds_len < 128 || memcmp(dds + 84, "DXT1", 4) != 0)
            return -1;
        size_t body_len = (size_t)tw * th / 2;
        if (128 + body_len > dds_len)
            return -1;
        const uint8_t *body = dds + 128;
        for (int by = 0; by < th; by += 4) {
            for (int bx = 0; bx < tw; bx += 4) {
                int k = (by / 4) * (tw / 4) + bx / 4;
                const uint8_t *blk = body + k * 8;
                int r[16], g[16], b[16];
                decode_bc1_block(blk, r, g, b);
                for (int y = 0; y < 4; y++) {
                    for (int x = 0; x < 4; x++) {
                        int i = y * 4 + x;
                        size_t o = ((size_t)(by + y) * tw + (bx + x)) * 4;
                        px[o] = (uint8_t)r[i];
                        px[o + 1] = (uint8_t)g[i];
                        px[o + 2] = (uint8_t)b[i];
                        px[o + 3] = 255;
                    }
                }
            }
        }
        *w = tw;
        *h = th;
        return 0;
    }

    /* RGBA32 */
    if (flags != 0x41)
        return -1;
    if (fci_pred_u32le(dds + 88) != 32)
        return -1;
    uint32_t mr = fci_pred_u32le(dds + 92);
    uint32_t mg = fci_pred_u32le(dds + 96);
    uint32_t mb = fci_pred_u32le(dds + 100);
    uint32_t ma = fci_pred_u32le(dds + 104);
    if (mr != 0xFF0000 || mg != 0xFF00 || mb != 0xFF || ma != 0xFF000000)
        return -1;
    if (128 + need > dds_len)
        return -1;
    const uint8_t *body = dds + 128;
    for (int i = 0; i < tw * th; i++) {
        /* BGRA -> RGBA */
        px[i * 4] = body[i * 4 + 2];     /* R */
        px[i * 4 + 1] = body[i * 4 + 1]; /* G */
        px[i * 4 + 2] = body[i * 4];     /* B */
        px[i * 4 + 3] = 255;             /* A (opaque) */
    }
    *w = tw;
    *h = th;
    return 0;
}

/* --- 2x2 box downsample --- */
static void box_downsample(uint8_t *px, int w, int h)
{
    uint8_t *tmp = malloc((size_t)(w / 2) * (h / 2) * 4);
    if (!tmp)
        return;
    for (int y = 0; y < h / 2; y++) {
        for (int x = 0; x < w / 2; x++) {
            size_t base = ((size_t)(y * 2) * w + x * 2) * 4;
            size_t o = ((size_t)y * (w / 2) + x) * 4;
            for (int c = 0; c < 4; c++) {
                int s = px[base + c] + px[base + (size_t)w * 4 + c] + px[base + 4 + c]
                        + px[base + (size_t)w * 4 + 4 + c];
                tmp[o + c] = (uint8_t)((s + 2) >> 2);
            }
        }
    }
    memcpy(px, tmp, (size_t)(w / 2) * (h / 2) * 4);
    free(tmp);
}

/* --- BC1 encode one 4x4 block --- */
void fci_pred_bc1_encode(const int *r, const int *g, const int *b, uint8_t *out)
{
    int c0r = r[0], c0g = g[0], c0b = b[0];
    int c1r = r[0], c1g = g[0], c1b = b[0];
    for (int i = 1; i < 16; i++) {
        if (r[i] > c0r)
            c0r = r[i];
        if (g[i] > c0g)
            c0g = g[i];
        if (b[i] > c0b)
            c0b = b[i];
        if (r[i] < c1r)
            c1r = r[i];
        if (g[i] < c1g)
            c1g = g[i];
        if (b[i] < c1b)
            c1b = b[i];
    }
    int p0 = (to565_r(c0r) << 11) | (to565_g(c0g) << 5) | to565_b(c0b);
    int p1 = (to565_r(c1r) << 11) | (to565_g(c1g) << 5) | to565_b(c1b);
    if (p0 < p1) {
        int t = p0;
        p0 = p1;
        p1 = t;
    }
    int e0r = expand565_r(p0), e0g = expand565_g(p0), e0b = expand565_b(p0);
    int e1r = expand565_r(p1), e1g = expand565_g(p1), e1b = expand565_b(p1);
    int pal_r[4], pal_g[4], pal_b[4];
    if (p0 == p1) {
        pal_r[0] = pal_r[1] = pal_r[2] = pal_r[3] = e0r;
        pal_g[0] = pal_g[1] = pal_g[2] = pal_g[3] = e0g;
        pal_b[0] = pal_b[1] = pal_b[2] = pal_b[3] = e0b;
    } else {
        pal_r[0] = e0r;
        pal_g[0] = e0g;
        pal_b[0] = e0b;
        pal_r[1] = e1r;
        pal_g[1] = e1g;
        pal_b[1] = e1b;
        pal_r[2] = (2 * e0r + e1r) / 3;
        pal_g[2] = (2 * e0g + e1g) / 3;
        pal_b[2] = (2 * e0b + e1b) / 3;
        pal_r[3] = (e0r + 2 * e1r) / 3;
        pal_g[3] = (e0g + 2 * e1g) / 3;
        pal_b[3] = (e0b + 2 * e1b) / 3;
    }
    out[0] = (uint8_t)(p0 & 0xFF);
    out[1] = (uint8_t)(p0 >> 8);
    out[2] = (uint8_t)(p1 & 0xFF);
    out[3] = (uint8_t)(p1 >> 8);
    uint8_t rowbytes[4] = {0, 0, 0, 0};
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            int i = y * 4 + x;
            int best = 0, bestd = 0x7FFFFFFF;
            for (int j = 0; j < 4; j++) {
                int dr = r[i] - pal_r[j];
                int dg = g[i] - pal_g[j];
                int db = b[i] - pal_b[j];
                int d = dr * dr + dg * dg + db * db;
                if (d < bestd) {
                    best = j;
                    bestd = d;
                }
            }
            rowbytes[y] |= (uint8_t)(best << (2 * x));
        }
    }
    memcpy(out + 4, rowbytes, 4);
}

/* --- main entry: dxt1_body --- */
int fci_pred_dxt1_body(const uint8_t *dds, size_t dds_len, int size, uint8_t *out, size_t out_cap,
                       size_t *out_len)
{
    if ((size_t)size * size * 4 > 128 * 1024)
        return -1;
    uint8_t *px = malloc(128 * 1024 * 4);
    if (!px)
        return -1;
    int w, h;
    if (decode_dds(dds, dds_len, &w, &h, px, 128 * 1024 * 4) != 0) {
        free(px);
        return -1;
    }
    if (w != h) {
        free(px);
        return -1;
    }
    while (w > size) {
        box_downsample(px, w, h);
        w /= 2;
        h /= 2;
    }
    if (w != size) {
        free(px);
        return -1;
    }
    size_t body_size = (size_t)size * size / 2;
    if (body_size > out_cap) {
        free(px);
        return -1;
    }
    for (int by = 0; by < size; by += 4) {
        for (int bx = 0; bx < size; bx += 4) {
            int r[16], g[16], b[16];
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++) {
                    size_t o = ((size_t)(by + y) * size + (bx + x)) * 4;
                    int i = y * 4 + x;
                    r[i] = px[o];
                    g[i] = px[o + 1];
                    b[i] = px[o + 2];
                }
            }
            int k = (by / 4) * (size / 4) + bx / 4;
            fci_pred_bc1_encode(r, g, b, out + k * 8);
        }
    }
    free(px);
    *out_len = body_size;
    return 0;
}
