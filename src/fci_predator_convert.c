/* Predator map converter: STFS package -> Evolution user-map save folder.
 * Ported from tools/predator_map.py. Produces byte-identical output.
 *
 * fci_pred_convert returns the output files in memory (no file system access).
 * The caller (CLI or Win32 glue) writes the files.
 */
#include "fci_predator_common.h"
#include "fci_predator_stfs.h"
#include "fci_predator_zip.h"
#include "fci_predator_crcforge.h"
#include "fci_predator_dxt1.h"
#include "fci_predator_inflate.h"
#include "fci_predator_convert.h"
#include "fci_turn_wire.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* --- constants --- */
static const uint8_t ZERO_KEY[16] = {0};
#define FC2_SAVE_NAME        "FC2_Save"
#define ID_LEN               31
#define MAP_SIZE             0x1F0000
#define PAD_BYTE             0x01
#define LEVELDATA_MARKER     "<LevelData"
#define LEVELDATA_MARKER_LEN 10
#define LEVELDATA_SUFFIX     "\\leveldata.xml"
#define LEVELDATA_SUFFIX_LEN 14
#define FC2_DESC_OFF         0x14
#define FC2_DESC_LEN         0x54
#define FC2_AUTH_OFF         0x68

/* --- helpers --- */
static int find_mem(const uint8_t *hay, size_t hay_len, const uint8_t *needle, size_t needle_len,
                    size_t *found_at)
{
    if (needle_len > hay_len)
        return -1;
    for (size_t i = 0; i + needle_len <= hay_len; i++) {
        if (memcmp(hay + i, needle, needle_len) == 0) {
            *found_at = i;
            return 0;
        }
    }
    return -1;
}

static uint32_t entry_key(const char *map_id, const char *name)
{
    char path[512];
    int pos = 0;
    pos += snprintf(path + pos, sizeof(path) - pos, "\\levels\\%s\\", map_id);
    for (const char *p = name; *p; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z')
            c = c - 'A' + 'a';
        if (c == '/')
            c = '\\';
        path[pos++] = c;
    }
    path[pos] = 0;
    return fci_tw_crc32((const uint8_t *)path, pos);
}

/* --- screenshot.xbt (the editor's list preview) ---
 *
 * The editor's list preview loader (sub_00052090) mounts each listed map and
 * checks for \Levels\<id>\screenshot.xbt; when it is missing it returns
 * WITHOUT unmounting, leaking one of the 32 archive slots per listed map.
 * Every editor-saved map carries one, so the converter writes one like the
 * editor's: a 32-byte header then 32768 bytes of DXT1 for a 256x256 image,
 * blocks in linear order (no swizzle).
 *
 * Header (32 bytes): `00 01 04 03`, then u32 LE width (256), height (256),
 * data size (0x8000), 0x10, 1, 1, 0. The picture is the map's own screenshot,
 * embedded in FC2_Save at 0x88 as a 256x256 DXT1 DDS (128-byte header, then
 * 32768 DXT1 bytes, linear, little-endian); the bytes are copied verbatim.
 * Only when the DDS check (magic, 256x256, DXT1, FC2_Save long enough) fails
 * does it fall back to the STFS thumbnail (size u32be @ 0x1712, data @ 0x171A)
 * decoded, scaled to 256x256 and encoded as DXT1. A missing or undecodable
 * thumbnail becomes a plain mid-grey picture.
 */
#define SCREENSHOT_SIZE 32800 /* 32-byte header + 32768 DXT1 bytes for 256x256 */
static const uint8_t SCREENSHOT_HEADER[32] = {
        0x00, 0x01, 0x04, 0x03, 0x00, 0x01, 0x00, 0x00, /* 256 LE */
        0x00, 0x01, 0x00, 0x00,                         /* 256 LE */
        0x00, 0x80, 0x00, 0x00,                         /* 0x8000 LE */
        0x10, 0x00, 0x00, 0x00,                         /* 0x10 LE */
        0x01, 0x00, 0x00, 0x00,                         /* 1 */
        0x01, 0x00, 0x00, 0x00,                         /* 1 */
        0x00, 0x00, 0x00, 0x00,                         /* 0 */
};

/* The PNG Paeth predictor (the nearest of a, b, c to a+b-c). */
static int paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p - a, pb = p - b, pc = p - c;
    if (pa < 0)
        pa = -pa;
    if (pb < 0)
        pb = -pb;
    if (pc < 0)
        pc = -pc;
    if (pa <= pb && pa <= pc)
        return a;
    if (pb <= pc)
        return b;
    return c;
}

/* Adler-32 checksum (the PNG IDAT zlib trailer). */
static uint32_t adler32(const uint8_t *data, size_t len)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; i++) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

/* Decode a PNG (8-bit, colour type 2 RGB or 6 RGBA, non-interlaced) to
 * w x h RGBA (w*h*4 bytes, RGB order, alpha forced opaque for RGB). The five
 * scanline filters (None/Sub/Up/Average/Paeth) are all applied. A bad
 * signature, a non-8-bit depth, an unsupported colour type, interlacing, a
 * truncated chunk or a short/corrupt IDAT stream is an error. */
static int png_decode(const uint8_t *data, size_t len, int *out_w, int *out_h, uint8_t *out_px,
                      size_t out_cap)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (len < 8 || memcmp(data, sig, 8) != 0)
        return -1;
    const uint8_t *ihdr = NULL;
    size_t ihdr_len = 0;
    uint8_t *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;
    size_t off = 8;
    int ok = 0;
    while (off + 8 <= len) {
        uint32_t cl = fci_pred_u32be(data + off);
        const uint8_t *typ = data + off + 4;
        if (len - off < 12 || cl > len - off - 12) /* written so a crafted length cannot wrap */
            goto done;
        const uint8_t *chunk = data + off + 8;
        if (memcmp(typ, "IHDR", 4) == 0) {
            ihdr = chunk;
            ihdr_len = cl;
        } else if (memcmp(typ, "IDAT", 4) == 0) {
            if (idat_len + cl > idat_cap) {
                size_t ncap = idat_cap ? idat_cap * 2 : 4096;
                if (ncap < idat_len + cl)
                    ncap = idat_len + cl;
                uint8_t *n = realloc(idat, ncap);
                if (!n)
                    goto done;
                idat = n;
                idat_cap = ncap;
            }
            memcpy(idat + idat_len, chunk, cl);
            idat_len += cl;
        } else if (memcmp(typ, "IEND", 4) == 0) {
            break;
        }
        off += 12 + cl;
    }
    if (!ihdr || ihdr_len != 13)
        goto done;
    uint32_t w32 = fci_pred_u32be(ihdr), h32 = fci_pred_u32be(ihdr + 4);
    if (w32 < 1 || w32 > 1024 || h32 < 1 || h32 > 1024) /* untrusted: bound before any size math */
        goto done;
    int w = (int)w32, h = (int)h32;
    int bd = ihdr[8], ct = ihdr[9], comp = ihdr[10], flt = ihdr[11], inter = ihdr[12];
    if (bd != 8 || (ct != 2 && ct != 6) || comp != 0 || flt != 0 || inter != 0)
        goto done;
    int channels = (ct == 2) ? 3 : 4;
    int bpp = w * channels;
    size_t raw_len = (size_t)h * (1 + bpp);
    uint8_t *raw = malloc(raw_len);
    if (!raw)
        goto done;
    /* zlib wrapper: 2-byte header + DEFLATE + 4-byte Adler-32 trailer */
    if (idat_len < 6) {
        free(raw);
        goto done;
    }
    if ((idat[0] * 256 + idat[1]) % 31 != 0) {
        free(raw);
        goto done;
    }
    size_t raw_got = 0;
    int ir = fci_pred_inflate(idat + 2, idat_len - 6, raw, raw_len, &raw_got);
    if (ir != FCI_PRED_INFLATE_OK || raw_got != raw_len) {
        free(raw);
        goto done;
    }
    uint32_t stored = fci_pred_u32be(idat + idat_len - 4);
    if (adler32(raw, raw_len) != stored) {
        free(raw);
        goto done;
    }
    if ((size_t)w * h * 4 > out_cap) {
        free(raw);
        goto done;
    }
    uint8_t *prev = calloc((size_t)bpp, 1);
    if (!prev) {
        free(raw);
        goto done;
    }
    for (int y = 0; y < h; y++) {
        size_t row = (size_t)y * (1 + bpp);
        int f = raw[row];
        uint8_t *cur = raw + row + 1;
        if (f == 1) { /* Sub */
            for (int i = channels; i < bpp; i++)
                cur[i] = (uint8_t)(cur[i] + cur[i - channels]);
        } else if (f == 2) { /* Up */
            for (int i = 0; i < bpp; i++)
                cur[i] = (uint8_t)(cur[i] + prev[i]);
        } else if (f == 3) { /* Average */
            for (int i = 0; i < bpp; i++) {
                int a = (i >= channels) ? cur[i - channels] : 0;
                cur[i] = (uint8_t)(cur[i] + ((a + prev[i]) >> 1));
            }
        } else if (f == 4) { /* Paeth */
            for (int i = 0; i < bpp; i++) {
                int a = (i >= channels) ? cur[i - channels] : 0;
                int c = (i >= channels) ? prev[i - channels] : 0;
                cur[i] = (uint8_t)(cur[i] + paeth(a, prev[i], c));
            }
        } else if (f != 0) {
            free(prev);
            free(raw);
            goto done;
        }
        size_t o = (size_t)y * w * 4;
        if (channels == 4) {
            for (int x = 0; x < w; x++)
                memcpy(out_px + o + (size_t)x * 4, cur + (size_t)x * channels, 4);
        } else {
            for (int x = 0; x < w; x++) {
                memcpy(out_px + o + (size_t)x * 4, cur + (size_t)x * channels, 3);
                out_px[o + (size_t)x * 4 + 3] = 0xFF;
            }
        }
        memcpy(prev, cur, (size_t)bpp);
    }
    free(prev);
    free(raw);
    free(idat);
    *out_w = w;
    *out_h = h;
    ok = 1;
done:
    if (!ok && idat)
        free(idat);
    return ok ? 0 : -1;
}

/* Scale a w x h RGBA image to tw x th by box (area) average. Each destination
 * pixel averages the source pixels in the region it covers; a region smaller
 * than one source pixel falls back to the single nearest pixel, so an exact 4x
 * upscale of a 64x64 thumbnail replicates each pixel into a 4x4 block. Each
 * channel is (sum + count/2) / count (round to nearest). */
static void scale_rgba(const uint8_t *px, int w, int h, int tw, int th, uint8_t *out)
{
    for (int y = 0; y < th; y++) {
        int y0 = y * h / th;
        int y1 = (y + 1) * h / th;
        if (y1 < y0 + 1)
            y1 = y0 + 1;
        for (int x = 0; x < tw; x++) {
            int x0 = x * w / tw;
            int x1 = (x + 1) * w / tw;
            if (x1 < x0 + 1)
                x1 = x0 + 1;
            int s[4] = {0, 0, 0, 0};
            int count = 0;
            for (int sy = y0; sy < y1; sy++) {
                size_t base = (size_t)sy * w * 4;
                for (int sx = x0; sx < x1; sx++) {
                    size_t o = base + (size_t)sx * 4;
                    s[0] += px[o];
                    s[1] += px[o + 1];
                    s[2] += px[o + 2];
                    s[3] += px[o + 3];
                    count++;
                }
            }
            size_t o = (size_t)y * tw * 4 + (size_t)x * 4;
            for (int c = 0; c < 4; c++)
                out[o + c] = (uint8_t)((s[c] + count / 2) / count);
        }
    }
}

/* Encode a w x h RGBA image as a DXT1 body (w*h/2 bytes), 4x4 blocks in
 * linear row-major order (the same BC1 rules as fci_pred_dxt1_body; the alpha
 * channel is unused). w and h must be multiples of 4. */
static void rgba_to_dxt1(const uint8_t *px, int w, int h, uint8_t *out)
{
    for (int by = 0; by < h; by += 4) {
        for (int bx = 0; bx < w; bx += 4) {
            int r[16], g[16], b[16];
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++) {
                    size_t o = ((size_t)(by + y) * w + (bx + x)) * 4;
                    int i = y * 4 + x;
                    r[i] = px[o];
                    g[i] = px[o + 1];
                    b[i] = px[o + 2];
                }
            }
            int k = (by / 4) * (w / 4) + bx / 4;
            fci_pred_bc1_encode(r, g, b, out + (size_t)k * 8);
        }
    }
}

/* The 32768-byte DXT1 body of the screenshot embedded in FC2_Save (a 256x256
 * DXT1 DDS at 0x88: 128-byte header, then the body, linear, little-endian).
 * Returns 1 and sets *body when the DDS check (magic, 256x256, DXT1, FC2_Save
 * long enough) passes; 0 otherwise. */
static int fc2_screenshot_body(const uint8_t *fc2, size_t fc2_len, const uint8_t **body)
{
    const size_t off = 0x88; /* the DDS in FC2_Save (the CRY region starts later) */
    if (fc2_len < off + 128 + 32768)
        return 0;
    const uint8_t *d = fc2 + off;
    if (memcmp(d, "DDS ", 4) != 0 || memcmp(d + 84, "DXT1", 4) != 0)
        return 0;
    if (fci_pred_u32le(d + 12) != 256 || fci_pred_u32le(d + 16) != 256)
        return 0;
    *body = d + 128;
    return 1;
}

/* Build the 32800-byte screenshot.xbt: the map's own screenshot embedded in
 * FC2_Save at 0x88 (a 256x256 DXT1 DDS), copied verbatim behind the 32-byte
 * header. When the DDS check fails, the STFS thumbnail is decoded, scaled to
 * 256x256 and encoded as DXT1; when it is NULL or undecodable, a plain
 * mid-grey picture is used; a note is printed to stderr only when a thumbnail
 * was present but unusable. out must hold SCREENSHOT_SIZE bytes. */
static void make_screenshot(const uint8_t *fc2, size_t fc2_len, const uint8_t *thumbnail, size_t thumb_len,
                            uint8_t *out)
{
    const uint8_t *shot_body = NULL;
    if (fc2_screenshot_body(fc2, fc2_len, &shot_body)) {
        memcpy(out, SCREENSHOT_HEADER, 32);
        memcpy(out + 32, shot_body, 32768);
        return;
    }
    uint8_t *px = NULL;
    if (thumbnail) {
        uint8_t *dec = malloc(65536 * 4);
        if (dec) {
            int w, h;
            if (png_decode(thumbnail, thumb_len, &w, &h, dec, 65536 * 4) == 0) {
                px = malloc(256 * 256 * 4);
                if (px)
                    scale_rgba(dec, w, h, 256, 256, px);
            }
            free(dec);
        }
        if (!px)
            fprintf(stderr, "screenshot: thumbnail is not a usable PNG; using mid-grey\n");
    }
    if (!px) {
        px = malloc(256 * 256 * 4);
        if (!px)
            return;
        for (int i = 0; i < 256 * 256 * 4; i++)
            px[i] = 128; /* mid-grey, opaque */
    }
    memcpy(out, SCREENSHOT_HEADER, 32);
    rgba_to_dxt1(px, 256, 256, out + 32);
    free(px);
}

/* Encode one UTF-16BE code unit as Latin-1 (one byte per character).
 * Code points 0x00-0xFF map to the same byte value.
 * Code points above U+00FF and lone surrogates become '?'.
 * Returns 1 (always one byte). */
static int utf16be_to_latin1(uint16_t c, uint8_t *out, int cap)
{
    if (cap < 1)
        return -1;
    if (c <= 0xFF)
        out[0] = (uint8_t)c;
    else
        out[0] = '?';
    return 1;
}

/* Decode a NUL-terminated UTF-16BE string from fc2[off..off+len] into a
 * Latin-1 buffer. Stops at the first U+0000. Leading NULs yield an empty
 * string. Code points above U+00FF become '?'. */
static void utf16be_field_to_latin1(const uint8_t *fc2, size_t fc2_len, size_t off, size_t max_chars,
                                    char *out, size_t out_cap)
{
    out[0] = 0;
    if (off + max_chars * 2 > fc2_len)
        max_chars = (fc2_len - off) / 2;
    size_t o = 0;
    for (size_t i = 0; i < max_chars; i++) {
        uint16_t c = (uint16_t)(fc2[off + i * 2] << 8 | fc2[off + i * 2 + 1]);
        if (c == 0)
            break;
        if (o >= out_cap - 1)
            break;
        utf16be_to_latin1(c, (uint8_t *)out + o, 1);
        o++;
    }
    out[o] = 0;
}

static void fc2_save_meta(const uint8_t *fc2, size_t fc2_len, char *desc, size_t desc_cap, char *auth,
                          size_t auth_cap)
{
    utf16be_field_to_latin1(fc2, fc2_len, FC2_DESC_OFF, FC2_DESC_LEN / 2, desc, desc_cap);
    utf16be_field_to_latin1(fc2, fc2_len, FC2_AUTH_OFF, (fc2_len - FC2_AUTH_OFF) / 2, auth, auth_cap);
}

/* True if the string is empty or contains only spaces/tabs. */
static int is_blank(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return *s == 0;
}

static void xml_escape(const char *in, fci_pred_buf *out)
{
    for (const char *p = in; *p; p++) {
        switch (*p) {
        case '&':
            fci_pred_buf_put(out, "&amp;", 5);
            break;
        case '<':
            fci_pred_buf_put(out, "&lt;", 4);
            break;
        case '>':
            fci_pred_buf_put(out, "&gt;", 4);
            break;
        case '"':
            fci_pred_buf_put(out, "&quot;", 6);
            break;
        case '\'':
            fci_pred_buf_put(out, "&apos;", 6);
            break;
        default:
            fci_pred_buf_put_byte(out, (uint8_t)*p);
        }
    }
}

static int add_level_info(uint8_t *payload, size_t *plen, size_t pcap, const char *name, const char *author,
                          const char *desc)
{
    size_t li;
    if (find_mem(payload, *plen, (const uint8_t *)"<LevelInfo", 10, &li) != 0)
        return FCI_PRED_ERR_FORMAT;
    size_t end = li + 10;
    fci_pred_buf ins;
    fci_pred_buf_init(&ins);
    fci_pred_buf_put(&ins, " LocalizedName=\"", 16);
    xml_escape(name, &ins);
    fci_pred_buf_put(&ins, "\" Author=\"", 10);
    xml_escape(author, &ins);
    fci_pred_buf_put(&ins, "\" Description=\"", 15);
    xml_escape(desc, &ins);
    fci_pred_buf_put(&ins, "\"", 1);
    if (*plen + ins.len > pcap) {
        fci_pred_buf_free(&ins);
        return FCI_PRED_ERR_OOM;
    }
    memmove(payload + end + ins.len, payload + end, *plen - end);
    memcpy(payload + end, ins.data, ins.len);
    *plen += ins.len;
    fci_pred_buf_free(&ins);
    return FCI_PRED_OK;
}

typedef struct {
    uint32_t offset;
    uint32_t size;
    uint32_t hash;
    uint8_t *payload;
    size_t payload_len;
} pred_entry;

static int find_entry_by_hash(pred_entry *entries, int n, uint32_t hash)
{
    for (int i = 0; i < n; i++)
        if (entries[i].hash == hash)
            return i;
    return -1;
}

/* Mission repair: a map saved by the fcmaps.net editor has its default
 * mission (mission_mission0.xml) replaced by a text placeholder, which the
 * Evolution editor cannot parse (it loads mission0 on open and crashes on the
 * null node). mission0 is replaced by the best valid sibling (FFA first); any
 * other broken mission is dropped from leveldata.xml's <Missions> list. */
#define FCMAPS_MARKER     "fcmaps.net"
#define FCMAPS_MARKER_LEN 10

/* True if a mission payload is usable: after whitespace it starts with '<'
 * and is not the fcmaps.net placeholder note. */
static int is_valid_mission(const uint8_t *p, size_t len)
{
    size_t i = 0;
    while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n'))
        i++;
    if (i >= len || p[i] != '<')
        return 0;
    if (find_mem(p, len, (const uint8_t *)FCMAPS_MARKER, FCMAPS_MARKER_LEN, NULL) == 0)
        return 0;
    return 1;
}

/* Remove one <Mission ... File="file" /> line (and its leading newline+indent)
 * from the leveldata payload. The element's data stays in the .dat, unreferenced.
 * Returns FCI_PRED_OK and a fresh buffer in *out / *out_len. */
static int drop_mission_line(const uint8_t *ld, size_t ld_len, const char *file, uint8_t **out,
                             size_t *out_len)
{
    size_t flen = strlen(file);
    size_t start = 0;
    for (;;) {
        size_t rel;
        if (find_mem(ld + start, ld_len - start, (const uint8_t *)"<Mission", 8, &rel) != 0)
            return FCI_PRED_ERR_FORMAT;
        size_t abs_start = start + rel;
        /* the element ends at the next '>' */
        size_t gt;
        if (find_mem(ld + abs_start, ld_len - abs_start, (const uint8_t *)">", 1, &gt) != 0)
            return FCI_PRED_ERR_FORMAT;
        size_t el_end = abs_start + gt; /* position of '>' */
        /* locate File=" inside the element */
        size_t fp;
        if (find_mem(ld + abs_start, el_end - abs_start, (const uint8_t *)"File=\"", 6, &fp) != 0) {
            start = abs_start + 1;
            continue;
        }
        size_t fname_at = abs_start + fp + 6;
        if (fname_at + flen > ld_len || memcmp(ld + fname_at, file, flen) != 0
            || ld[fname_at + flen] != '"') {
            start = abs_start + 1;
            continue;
        }
        /* matched: drop from the preceding newline (if any) through el_end+1 */
        size_t drop_from = abs_start;
        if (drop_from > 0 && (ld[drop_from - 1] == '\n' || ld[drop_from - 1] == '\r'))
            drop_from--;
        size_t new_len = ld_len - (el_end + 1 - drop_from);
        uint8_t *nb = malloc(new_len + 1);
        if (!nb)
            return FCI_PRED_ERR_OOM;
        memcpy(nb, ld, drop_from);
        memcpy(nb + drop_from, ld + el_end + 1, ld_len - (el_end + 1));
        *out = nb;
        *out_len = new_len;
        return FCI_PRED_OK;
    }
}

/* Repair the broken missions of one level. `entries`/`n` is the entry array
 * (payloads already in place), `ld` the index of the leveldata entry, `map_id`
 * the forged id, `map_name` for the warning. mission0 is replaced by the best
 * valid sibling (FFA first, else the first valid mission in list order); the
 * other broken missions are dropped from the leveldata <Missions> list.
 * Returns FCI_PRED_OK on success (no broken missions is a no-op). */
static int sanitize_missions(pred_entry *entries, uint32_t n, uint32_t ld, const char *map_id,
                             const char *map_name)
{
    uint8_t *ldp = entries[ld].payload;
    size_t ldl = entries[ld].payload_len;

    /* Parse the <Missions> block: collect File="..." names in order. */
    size_t ms;
    if (find_mem(ldp, ldl, (const uint8_t *)"<Missions>", 10, &ms) != 0)
        return FCI_PRED_OK;
    size_t me;
    if (find_mem(ldp + ms + 10, ldl - ms - 10, (const uint8_t *)"</Missions>", 11, &me) != 0)
        return FCI_PRED_OK;
    me += ms + 10;
    /* up to 8 missions, names up to 63 chars */
    char files[8][64];
    uint32_t nf = 0;
    size_t pos = ms + 10; /* just past '<Missions>' */
    while (nf < 8) {
        size_t fp;
        if (find_mem(ldp + pos, me - pos, (const uint8_t *)"File=\"", 6, &fp) != 0)
            break;
        size_t at = pos + fp + 6;
        size_t qe;
        if (find_mem(ldp + at, me - at, (const uint8_t *)"\"", 1, &qe) != 0)
            break;
        if (qe > 63)
            break;
        memcpy(files[nf], ldp + at, qe);
        files[nf][qe] = 0;
        nf++;
        pos = at + qe + 1;
    }
    if (nf == 0)
        return FCI_PRED_OK;

    /* Resolve each file to an entry index and test validity. */
    int valid[8] = {0};
    int eidx[8];
    uint32_t nbroken = 0;
    for (uint32_t k = 0; k < nf; k++) {
        uint32_t h = entry_key(map_id, files[k]);
        int ei = find_entry_by_hash(entries, (int)n, h);
        eidx[k] = ei;
        if (ei >= 0 && is_valid_mission(entries[ei].payload, entries[ei].payload_len))
            valid[k] = 1;
        else
            nbroken++;
    }
    if (nbroken == 0)
        return FCI_PRED_OK;

    /* mission0 (the default mission): replace with the best valid sibling. */
    int m0 = -1;
    for (uint32_t k = 0; k < nf; k++)
        if (strcmp(files[k], "mission_mission0.xml") == 0) {
            m0 = (int)k;
            break;
        }
    if (m0 >= 0 && !valid[m0]) {
        int rep = -1;
        for (uint32_t k = 0; k < nf; k++)
            if (valid[k] && strcmp(files[k], "mission_FFA.xml") == 0) {
                rep = (int)k;
                break;
            }
        if (rep < 0)
            for (uint32_t k = 0; k < nf; k++)
                if (valid[k]) {
                    rep = (int)k;
                    break;
                }
        if (rep < 0)
            return FCI_PRED_ERR_LOGIC; /* no valid sibling to replace with */
        uint8_t *np = malloc(entries[eidx[rep]].payload_len);
        if (!np)
            return FCI_PRED_ERR_OOM;
        memcpy(np, entries[eidx[rep]].payload, entries[eidx[rep]].payload_len);
        free(entries[eidx[m0]].payload);
        entries[eidx[m0]].payload = np;
        entries[eidx[m0]].payload_len = entries[eidx[rep]].payload_len;
        fprintf(stderr, "%s: %s is not valid XML; replaced with %s\n", map_name, files[m0], files[rep]);
    }

    /* The other broken missions: drop them from the <Missions> list. On the
     * first drop, free(cur) releases the original entries[ld].payload, so the
     * final `cur` buffer is the only live one and becomes the new payload. */
    uint8_t *cur = ldp;
    size_t curl = ldl;
    int changed = 0;
    for (uint32_t k = 0; k < nf; k++) {
        if (valid[k] || (int)k == m0)
            continue;
        uint8_t *next = NULL;
        size_t nextl = 0;
        if (drop_mission_line(cur, curl, files[k], &next, &nextl) != FCI_PRED_OK) {
            free(next);
            /* the caller frees entries[ld].payload: hand it the live buffer, not one already freed */
            entries[ld].payload = cur;
            entries[ld].payload_len = curl;
            return FCI_PRED_ERR_FORMAT;
        }
        free(cur);
        cur = next;
        curl = nextl;
        changed = 1;
        fprintf(stderr, "%s: %s is not valid XML; dropped from the mission list\n", map_name, files[k]);
    }
    if (changed) {
        entries[ld].payload = cur; /* original already freed as the first cur */
        entries[ld].payload_len = curl;
    }
    /* else: cur == ldp == entries[ld].payload, untouched; leave it */
    return FCI_PRED_OK;
}

static int forge_map_id(const uint8_t *fc2, size_t fc2_len, uint32_t ld_hash, char *out_id, size_t out_cap)
{
    uint32_t target
            = fci_pred_crc_state_before(ld_hash, (const uint8_t *)LEVELDATA_SUFFIX, LEVELDATA_SUFFIX_LEN);
    uint32_t start = fci_pred_crc_fwd(0xFFFFFFFF, (const uint8_t *)"\\levels\\", 8);
    for (int salt = 0; salt < 64; salt++) {
        uint8_t hash[20];
        if (salt == 0) {
            fci_tw_sha1(fc2, (int)fc2_len, hash);
        } else {
            uint8_t *tmp = malloc(fc2_len + 1);
            if (!tmp)
                return FCI_PRED_ERR_OOM;
            memcpy(tmp, fc2, fc2_len);
            tmp[fc2_len] = (uint8_t)salt;
            fci_tw_sha1(tmp, (int)fc2_len + 1, hash);
            free(tmp);
        }
        static const char hexd[] = "0123456789abcdef";
        uint8_t tmpl[ID_LEN];
        for (int i = 0; i < 8; i++) {
            tmpl[i * 2] = (uint8_t)hexd[hash[i] >> 4];
            tmpl[i * 2 + 1] = (uint8_t)hexd[hash[i] & 0xF];
        }
        memcpy(tmpl + 16, "2008", 4);
        memset(tmpl + 20, '0', ID_LEN - 20);
        int free_pos[11];
        for (int i = 0; i < 11; i++)
            free_pos[i] = 20 + i;
        if (fci_pred_crc_forge(start, tmpl, ID_LEN, free_pos, 11, target)) {
            if (out_cap < ID_LEN + 1)
                return FCI_PRED_ERR_OOM;
            memcpy(out_id, tmpl, ID_LEN);
            out_id[ID_LEN] = 0;
            return FCI_PRED_OK;
        }
    }
    return FCI_PRED_ERR_LOGIC;
}

static int geomorph_delta(const int *H, int Hw, int Hh, int gx, int gy, int lx, int ly)
{
    int v = lx | ly;
    if (v == 0)
        return 0;
    int m = v & -v;
    int px = lx + (lx & m), py = ly + (ly & m);
    if (px > 32)
        px -= 2 * m;
    if (py > 32)
        py -= 2 * m;
    int hx = gx - lx + px, hy = gy - ly + py;
    if (hx < 0)
        hx = 0;
    if (hx > 128)
        hx = 128;
    if (hy < 0)
        hy = 0;
    if (hy > 128)
        hy = 128;
    int h1 = H[hy * Hw + hx];
    if (gx < 0)
        gx = 0;
    if (gx > 128)
        gx = 128;
    if (gy < 0)
        gy = 0;
    if (gy > 128)
        gy = 128;
    int h2 = H[gy * Hw + gx];
    int d = h1 - h2;
    if (d < -32768)
        d = -32768;
    if (d > 32767)
        d = 32767;
    return d;
}

static int convert_sector(const uint8_t *sd, size_t sd_len, const int *H, int sx, int sy,
                          const uint8_t *diffuse, size_t diffuse_len, const uint8_t *shadow,
                          size_t shadow_len, uint8_t **out, size_t *out_len)
{
    if (sd_len < 0x38 || memcmp(sd, "KTDS", 4) != 0 || fci_pred_u32le(sd + 8) != 0x19)
        return FCI_PRED_ERR_FORMAT;
    uint32_t n = fci_pred_u32le(sd + 0x14);
    uint16_t ni = fci_pred_u16le(sd + 0x0E);
    uint32_t nv = fci_pred_u32le(sd + 0x10);
    uint16_t nr = fci_pred_u16le(sd + 0x18);
    size_t g = 0x38 + 72 * n + 8;
    size_t grid = g + 65 * 65 * 16;
    size_t recs_off = grid;
    size_t mesh_off = grid + 24 * nr;
    size_t mesh_len = sd_len - mesh_off;
    if (mesh_len != 2 * ni + 24 * nv)
        return FCI_PRED_ERR_FORMAT;

    uint8_t hdr[0x38];
    memcpy(hdr, sd, 0x38);
    hdr[8] = 0x17;
    hdr[9] = 0;
    hdr[10] = 0;
    hdr[11] = 0;

    fci_pred_buf body;
    fci_pred_buf_init(&body);
    fci_pred_buf_reserve(&body, 33 * 33 * 8);
    double min_h = 999999.0, max_h = -999999.0;
    for (int ly = 0; ly < 33; ly++) {
        for (int lx = 0; lx < 33; lx++) {
            int gx = sx * 32 + lx, gy = sy * 32 + ly;
            size_t co = g + 16 * (2 * ly * 65 + 2 * lx);
            const uint8_t *cell = sd + co;
            int h = fci_pred_u16le(cell + 2) & 0x7FFF;
            int delta = geomorph_delta(H, 129, 129, gx, gy, lx, ly);
            fci_pred_buf_put_byte(&body, (uint8_t)(delta & 0xFF));
            fci_pred_buf_put_byte(&body, (uint8_t)(delta >> 8));
            fci_pred_buf_put_u16le(&body, (uint16_t)h);
            fci_pred_buf_put(&body, cell + 12, 4);
            double hf = (double)h / 128.0;
            if (hf < min_h)
                min_h = hf;
            if (hf > max_h)
                max_h = hf;
        }
    }
    float fmin = (float)min_h, fmax = (float)max_h;
    memcpy(hdr + 0x20, &fmin, 4);
    memcpy(hdr + 0x24, &fmax, 4);

    uint8_t col64[2048], col32[512], light[2048];
    size_t c64l, c32l, ll;
    if (fci_pred_dxt1_body(diffuse, diffuse_len, 64, col64, sizeof(col64), &c64l) != 0) {
        fci_pred_buf_free(&body);
        return FCI_PRED_ERR_FORMAT;
    }
    if (fci_pred_dxt1_body(diffuse, diffuse_len, 32, col32, sizeof(col32), &c32l) != 0) {
        fci_pred_buf_free(&body);
        return FCI_PRED_ERR_FORMAT;
    }
    if (fci_pred_dxt1_body(shadow, shadow_len, 64, light, sizeof(light), &ll) != 0) {
        fci_pred_buf_free(&body);
        return FCI_PRED_ERR_FORMAT;
    }

    size_t total = 0x38 + 72 * n + 5 + 33 * 33 * 8 + 24 * nr + c64l + c32l + mesh_len + 8 + ll;
    uint8_t *ob = malloc(total);
    if (!ob) {
        fci_pred_buf_free(&body);
        return FCI_PRED_ERR_OOM;
    }
    size_t o = 0;
    memcpy(ob + o, hdr, 0x38);
    o += 0x38;
    memcpy(ob + o, sd + 0x38, 72 * n);
    o += 72 * n;
    memcpy(ob + o, "\x00\x00\x00\x00\x00", 5);
    o += 5;
    memcpy(ob + o, body.data, body.len);
    o += body.len;
    memcpy(ob + o, sd + recs_off, 24 * nr);
    o += 24 * nr;
    memcpy(ob + o, col64, c64l);
    o += c64l;
    memcpy(ob + o, col32, c32l);
    o += c32l;
    memcpy(ob + o, sd + mesh_off, mesh_len);
    o += mesh_len;
    ob[o] = 64;
    ob[o + 1] = 0;
    ob[o + 2] = 0;
    ob[o + 3] = 0;
    o += 4;
    ob[o] = 64;
    ob[o + 1] = 0;
    ob[o + 2] = 0;
    ob[o + 3] = 0;
    o += 4;
    memcpy(ob + o, light, ll);
    o += ll;
    fci_pred_buf_free(&body);
    *out = ob;
    *out_len = o;
    return FCI_PRED_OK;
}

static int insert_shortrange_shadow(const uint8_t *sr, size_t sr_len, const uint8_t *shadow,
                                    size_t shadow_len, uint8_t **out, size_t *out_len)
{
    if (shadow_len < 128 || memcmp(shadow + 84, "DXT1", 4) != 0)
        return FCI_PRED_ERR_FORMAT;
    int sw = (int)fci_pred_u32le(shadow + 12);
    int sh = (int)fci_pred_u32le(shadow + 16);
    if (sw != 128 || sh != 128)
        return FCI_PRED_ERR_FORMAT;
    size_t fk;
    if (find_mem(sr, sr_len, (const uint8_t *)"FLAO", 4, &fk) != 0)
        return FCI_PRED_ERR_FORMAT;
    size_t shdw_at;
    if (find_mem(sr, sr_len, (const uint8_t *)"SHDW", 4, &shdw_at) == 0)
        return FCI_PRED_ERR_FORMAT;
    size_t at = fk + 4 + 256 + 29;
    if (at > sr_len)
        return FCI_PRED_ERR_FORMAT;
    size_t total = sr_len + 12 + (shadow_len - 128);
    uint8_t *ob = malloc(total);
    if (!ob)
        return FCI_PRED_ERR_OOM;
    size_t o = 0;
    memcpy(ob + o, sr, at);
    o += at;
    memcpy(ob + o, "SHDW", 4);
    o += 4;
    ob[o] = 128;
    ob[o + 1] = 0;
    ob[o + 2] = 0;
    ob[o + 3] = 0;
    o += 4;
    ob[o] = 128;
    ob[o + 1] = 0;
    ob[o + 2] = 0;
    ob[o + 3] = 0;
    o += 4;
    memcpy(ob + o, shadow + 128, shadow_len - 128);
    o += shadow_len - 128;
    memcpy(ob + o, sr + at, sr_len - at);
    o += sr_len - at;
    *out = ob;
    *out_len = o;
    return FCI_PRED_OK;
}

static int swap_u32(const uint8_t *data, size_t data_len, int rec, uint8_t **out, size_t *out_len)
{
    if (data_len % 4)
        return FCI_PRED_ERR_FORMAT;
    uint32_t count = fci_pred_u32be(data);
    if ((size_t)count * rec + 4 != data_len)
        return FCI_PRED_ERR_FORMAT;
    int n_u32 = (int)(data_len / 4);
    uint8_t *ob = malloc(data_len);
    if (!ob)
        return FCI_PRED_ERR_OOM;
    for (int i = 0; i < n_u32; i++) {
        uint32_t v = fci_pred_u32be(data + i * 4);
        ob[i * 4] = v & 0xFF;
        ob[i * 4 + 1] = (v >> 8) & 0xFF;
        ob[i * 4 + 2] = (v >> 16) & 0xFF;
        ob[i * 4 + 3] = (v >> 24) & 0xFF;
    }
    *out = ob;
    *out_len = data_len;
    return FCI_PRED_OK;
}

static const uint8_t TERRAIN_SDAT_HDR[20]
        = {'K', 'N', 'R', 'T', 0x14, 0, 0, 0, 0x17, 0, 0, 0, 16, 0, 0, 0, 16, 0, 0, 0};

static void make_sig(const uint8_t *data, size_t len, uint8_t out[40])
{
    uint8_t inner[20];
    fci_tw_hmac_sha1(ZERO_KEY, 16, data, (int)len, inner);
    fci_tw_hmac_sha1(ZERO_KEY, 16, inner, 20, out);
    memcpy(out + 20, inner, 20);
}

static void save_folder_name(const uint8_t *pkg, size_t len, char out[13])
{
    uint8_t hash[20];
    fci_tw_sha1(pkg, (int)len, hash);
    static const char hexd[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        out[i * 2] = hexd[hash[i] >> 4];
        out[i * 2 + 1] = hexd[hash[i] & 0xF];
    }
    out[12] = 0;
}

static void make_save_meta(const char *name, const char *map_id, fci_pred_buf *out)
{
    char name40[41];
    memset(name40, ' ', 40);
    name40[40] = 0;
    int ni = 0;
    for (const char *p = name; *p && ni < 40; p++, ni++) {
        char c = *p;
        if (c >= 'a' && c <= 'z')
            c = c - 'a' + 'A';
        name40[ni] = c;
    }
    char ascii[128];
    int pos = snprintf(ascii, sizeof(ascii), "Name=%s1000%s\r\n", name40, map_id);
    fci_pred_buf_put_byte(out, 0xFF);
    fci_pred_buf_put_byte(out, 0xFE);
    for (int i = 0; i < pos; i++) {
        fci_pred_buf_put_byte(out, (uint8_t)ascii[i]);
        fci_pred_buf_put_byte(out, 0);
    }
}

static void make_save_image(fci_pred_buf *out)
{
    fci_pred_buf_reserve(out, out->len + 4096);
    memset(out->data + out->len, 0, 4096);
    memcpy(out->data + out->len, "XPR0", 4);
    out->len += 4096;
}

/* --- internal: convert one STFS package to in-memory output files --- */

/* Convert STFS package data to in-memory output files.
 * Returns 0 on success, negative on error.
 * On success, *out_files points to an array of pred_outfile, *out_nfiles is the count.
 * Caller must free each file's data and the array itself.
 * On failure, *out_reason points to a static string. */
static int convert_stfs_to_files(const uint8_t *stfs_data, size_t stfs_len, int allow_oversize,
                                 pred_outfile **out_files, int *out_nfiles, const char **out_reason)
{
    *out_files = NULL;
    *out_nfiles = 0;
    *out_reason = NULL;

    fci_pred_stfs_pkg stfs_pkg;
    memset(&stfs_pkg, 0, sizeof(stfs_pkg));
    if (fci_pred_stfs_read(stfs_data, stfs_len, &stfs_pkg) != FCI_PRED_OK) {
        *out_reason = "not a valid STFS package";
        return FCI_PRED_ERR_FORMAT;
    }

    /* Read FC2_Save */
    fci_pred_buf fc2;
    fci_pred_buf_init(&fc2);
    int found_fc2 = 0;
    for (int i = 0; i < stfs_pkg.n_entries; i++) {
        if (strcmp(stfs_pkg.entries[i].name, FC2_SAVE_NAME) == 0) {
            if (fci_pred_stfs_read_file(&stfs_pkg, &stfs_pkg.entries[i], &fc2) != FCI_PRED_OK) {
                fci_pred_buf_free(&fc2);
                fci_pred_stfs_free(&stfs_pkg);
                *out_reason = "cannot read FC2_Save";
                return FCI_PRED_ERR_FORMAT;
            }
            found_fc2 = 1;
            break;
        }
    }
    if (!found_fc2 || fc2.len == 0) {
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "no FC2_Save in package";
        return FCI_PRED_ERR_FORMAT;
    }

    /* Get metadata */
    char display[256] = "", publisher[256] = "";
    snprintf(display, sizeof(display), "%s", stfs_pkg.display_name);
    snprintf(publisher, sizeof(publisher), "%s", stfs_pkg.publisher);
    char desc[256] = "", auth[256] = "";
    fc2_save_meta(fc2.data, fc2.len, desc, sizeof(desc), auth, sizeof(auth));
    /* Trim only for the empty test; write the stored text (after first-NUL cut). */
    char author[41];
    const char *a_src = !is_blank(auth) ? auth : (!is_blank(publisher) ? publisher : "");
    int ai = 0;
    for (const char *p = a_src; *p && ai < 40; p++, ai++)
        author[ai] = *p;
    author[ai] = 0;
    char description[41];
    const char *d_src = !is_blank(desc) ? desc : "Player Created Map";
    int di = 0;
    for (const char *p = d_src; *p && di < 40; p++, di++)
        description[di] = *p;
    description[di] = 0;

    /* Parse the embedded index */
    size_t di2;
    if (find_mem(fc2.data, fc2.len, (const uint8_t *)"DAT2", 4, &di2) != 0) {
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "no DAT2 index";
        return FCI_PRED_ERR_FORMAT;
    }
    uint32_t count = di2 + 8 <= fc2.len ? fci_pred_u32le(fc2.data + di2 + 4) : 0;
    if (count == 0 || (uint64_t)count * 16 > fc2.len - di2 - 8) {
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "empty or truncated DAT2 index";
        return FCI_PRED_ERR_FORMAT;
    }

    /* Find CRY and compute the .dat end */
    size_t cry_off;
    if (find_mem(fc2.data, fc2.len, (const uint8_t *)"CRY\x01", 4, &cry_off) != 0) {
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "no CRY region";
        return FCI_PRED_ERR_FORMAT;
    }
    uint64_t end = 0;
    for (uint32_t k = 0; k < count; k++) {
        const uint8_t *p = fc2.data + di2 + 8 + (size_t)k * 16;
        uint64_t off = fci_pred_u32le(p);
        uint64_t sz = fci_pred_u32le(p + 4);
        if (off + sz > end)
            end = off + sz;
    }
    if (end > fc2.len - cry_off) {
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "DAT2 index overruns CRY region";
        return FCI_PRED_ERR_FORMAT;
    }
    const uint8_t *dat_orig = fc2.data + cry_off;

    /* Extract all entry payloads */
    pred_entry *entries = calloc(count, sizeof(pred_entry));
    if (!entries) {
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "out of memory";
        return FCI_PRED_ERR_OOM;
    }
    for (uint32_t k = 0; k < count; k++) {
        const uint8_t *p = fc2.data + di2 + 8 + k * 16;
        entries[k].offset = fci_pred_u32le(p);
        entries[k].size = fci_pred_u32le(p + 4);
        entries[k].hash = fci_pred_u32le(p + 12);
        entries[k].payload = malloc(entries[k].size);
        if (!entries[k].payload) {
            for (uint32_t j = 0; j < k; j++)
                free(entries[j].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "out of memory";
            return FCI_PRED_ERR_OOM;
        }
        memcpy(entries[k].payload, dat_orig + entries[k].offset, entries[k].size);
        entries[k].payload_len = entries[k].size;
    }

    /* Find the leveldata entry */
    int ld = -1;
    for (uint32_t k = 0; k < count; k++) {
        if (entries[k].payload_len >= LEVELDATA_MARKER_LEN
            && memcmp(entries[k].payload, LEVELDATA_MARKER, LEVELDATA_MARKER_LEN) == 0) {
            ld = (int)k;
            break;
        }
    }
    if (ld < 0) {
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "no leveldata entry";
        return FCI_PRED_ERR_FORMAT;
    }
    uint32_t ld_hash = entries[ld].hash;

    /* Add LevelInfo */
    {
        size_t new_cap = entries[ld].payload_len + 256;
        uint8_t *newp = realloc(entries[ld].payload, new_cap);
        if (!newp) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "out of memory";
            return FCI_PRED_ERR_OOM;
        }
        entries[ld].payload = newp;
        if (add_level_info(entries[ld].payload, &entries[ld].payload_len, new_cap, display, author,
                           description)
            != FCI_PRED_OK) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "cannot add LevelInfo";
            return FCI_PRED_ERR_FORMAT;
        }
    }

    /* Forge the map id */
    char map_id[ID_LEN + 1];
    if (forge_map_id(fc2.data, fc2.len, ld_hash, map_id, sizeof(map_id)) != FCI_PRED_OK) {
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "cannot forge map id";
        return FCI_PRED_ERR_LOGIC;
    }

    /* Repair broken mission XMLs (the fcmaps.net placeholder) */
    if (sanitize_missions(entries, count, (uint32_t)ld, map_id, display) != FCI_PRED_OK) {
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "mission repair failed";
        return FCI_PRED_ERR_LOGIC;
    }

    /* Build the height grid */
    int H[129 * 129];
    memset(H, 0, sizeof(H));
    for (int s = 0; s < 16; s++) {
        char sname[64];
        snprintf(sname, sizeof(sname), "sdat/sd%d.sdat", s);
        uint32_t h = entry_key(map_id, sname);
        int ei = find_entry_by_hash(entries, (int)count, h);
        if (ei < 0) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "missing sector sdat";
            return FCI_PRED_ERR_FORMAT;
        }
        const uint8_t *sd = entries[ei].payload;
        size_t sd_len = entries[ei].payload_len;
        if (sd_len < 0x38 || memcmp(sd, "KTDS", 4) != 0 || fci_pred_u32le(sd + 8) != 0x19) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "sector sdat is not Predator v0x19";
            return FCI_PRED_ERR_FORMAT;
        }
        uint32_t ns = fci_pred_u32le(sd + 0x14);
        size_t gs = 0x38 + 72 * ns + 8;
        int sx = s % 4, sy = s / 4;
        for (int ly = 0; ly < 33; ly++)
            for (int lx = 0; lx < 33; lx++) {
                size_t co = gs + 16 * (2 * ly * 65 + 2 * lx);
                H[(sy * 32 + ly) * 129 + (sx * 32 + lx)] = fci_pred_u16le(sd + co + 2) & 0x7FFF;
            }
    }

    /* Convert each sector */
    for (int s = 0; s < 16; s++) {
        char sname[64];
        snprintf(sname, sizeof(sname), "sdat/sd%d.sdat", s);
        uint32_t h_sd = entry_key(map_id, sname);
        int ei_sd = find_entry_by_hash(entries, (int)count, h_sd);
        snprintf(sname, sizeof(sname), "sdat/sd%d_diffuse_hi.xbt", s);
        uint32_t h_diff = entry_key(map_id, sname);
        int ei_diff = find_entry_by_hash(entries, (int)count, h_diff);
        snprintf(sname, sizeof(sname), "sdat/ShortRange%d_shadow_hi.xbt", s);
        uint32_t h_shad = entry_key(map_id, sname);
        int ei_shad = find_entry_by_hash(entries, (int)count, h_shad);
        snprintf(sname, sizeof(sname), "sdat/ShortRange%d.sdat", s);
        uint32_t h_sr = entry_key(map_id, sname);
        int ei_sr = find_entry_by_hash(entries, (int)count, h_sr);

        if (ei_sd < 0 || ei_diff < 0 || ei_shad < 0 || ei_sr < 0) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "missing sector files";
            return FCI_PRED_ERR_FORMAT;
        }

        uint8_t *new_sd = NULL;
        size_t new_sd_len = 0;
        if (convert_sector(entries[ei_sd].payload, entries[ei_sd].payload_len, H, s % 4, s / 4,
                           entries[ei_diff].payload, entries[ei_diff].payload_len, entries[ei_shad].payload,
                           entries[ei_shad].payload_len, &new_sd, &new_sd_len)
            != 0) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "sector conversion failed";
            return FCI_PRED_ERR_FORMAT;
        }
        free(entries[ei_sd].payload);
        entries[ei_sd].payload = new_sd;
        entries[ei_sd].payload_len = new_sd_len;

        uint8_t *new_sr = NULL;
        size_t new_sr_len = 0;
        if (insert_shortrange_shadow(entries[ei_sr].payload, entries[ei_sr].payload_len,
                                     entries[ei_shad].payload, entries[ei_shad].payload_len, &new_sr,
                                     &new_sr_len)
            != 0) {
            for (uint32_t k = 0; k < count; k++)
                free(entries[k].payload);
            free(entries);
            fci_pred_buf_free(&fc2);
            fci_pred_stfs_free(&stfs_pkg);
            *out_reason = "ShortRange shadow insertion failed";
            return FCI_PRED_ERR_FORMAT;
        }
        free(entries[ei_sr].payload);
        entries[ei_sr].payload = new_sr;
        entries[ei_sr].payload_len = new_sr_len;
    }

    /* Drop the 32 texture entries (data inlined above) */
    for (int s = 0; s < 16; s++) {
        char sname[64];
        snprintf(sname, sizeof(sname), "sdat/sd%d_diffuse_hi.xbt", s);
        int ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            free(entries[ei].payload);
            entries[ei].payload = NULL;
            entries[ei].payload_len = 0;
        }
        snprintf(sname, sizeof(sname), "sdat/ShortRange%d_shadow_hi.xbt", s);
        ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            free(entries[ei].payload);
            entries[ei].payload = NULL;
            entries[ei].payload_len = 0;
        }
    }

    /* Swap u32 + terrain header */
    {
        char sname[64];
        snprintf(sname, sizeof(sname), "sdat/sector_info.sdat");
        int ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            uint8_t *nd = NULL;
            size_t nl = 0;
            if (swap_u32(entries[ei].payload, entries[ei].payload_len, 6, &nd, &nl) == 0) {
                free(entries[ei].payload);
                entries[ei].payload = nd;
                entries[ei].payload_len = nl;
            }
        }
        snprintf(sname, sizeof(sname), "sdat/sector_names.sdat");
        ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            uint8_t *nd = NULL;
            size_t nl = 0;
            if (swap_u32(entries[ei].payload, entries[ei].payload_len, 132, &nd, &nl) == 0) {
                free(entries[ei].payload);
                entries[ei].payload = nd;
                entries[ei].payload_len = nl;
            }
        }
        snprintf(sname, sizeof(sname), "sdat/terrain.sdat");
        ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            uint8_t *nd = malloc(20);
            if (nd) {
                memcpy(nd, TERRAIN_SDAT_HDR, 20);
                free(entries[ei].payload);
                entries[ei].payload = nd;
                entries[ei].payload_len = 20;
            }
        }
        snprintf(sname, sizeof(sname), "zipline.dat");
        ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            uint8_t *nd = NULL;
            size_t nl = 0;
            if (swap_u32(entries[ei].payload, entries[ei].payload_len, 12, &nd, &nl) == 0) {
                free(entries[ei].payload);
                entries[ei].payload = nd;
                entries[ei].payload_len = nl;
            }
        }
        snprintf(sname, sizeof(sname), "mountedweapon.dat");
        ei = find_entry_by_hash(entries, (int)count, entry_key(map_id, sname));
        if (ei >= 0) {
            uint8_t *nd = NULL;
            size_t nl = 0;
            if (swap_u32(entries[ei].payload, entries[ei].payload_len, 16, &nd, &nl) == 0) {
                free(entries[ei].payload);
                entries[ei].payload = nd;
                entries[ei].payload_len = nl;
            }
        }
    }

    /* Compact (remove dropped entries), sort by offset for .dat layout */
    uint32_t n2 = 0;
    for (uint32_t k = 0; k < count; k++) {
        if (!entries[k].payload)
            continue;
        if (n2 != k)
            entries[n2] = entries[k];
        n2++;
    }
    count = n2;
    /* Sort by offset for .dat layout */
    for (uint32_t i = 1; i < count; i++) {
        pred_entry key = entries[i];
        int j = (int)i - 1;
        while (j >= 0 && entries[j].offset > key.offset) {
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }
    uint32_t new_off = 0;
    for (uint32_t k = 0; k < count; k++) {
        entries[k].offset = new_off;
        new_off += (uint32_t)entries[k].payload_len;
    }

    /* screenshot.xbt: the preview the editor's list loads (sub_00052090). Laid
     * in before the entry with the highest offset, which fit_to_map_size then
     * stretches to fill MAP_SIZE (as the editor's .dat does) -- so the
     * screenshot stays exactly SCREENSHOT_SIZE bytes and no filler entry is
     * invented. The picture is the map's own screenshot embedded in FC2_Save
     * at 0x88 (a 256x256 DXT1 DDS, copied verbatim); the STFS thumbnail (size
     * u32be @ 0x1712, data @ 0x171A) is only the fallback, and a missing or
     * undecodable one becomes mid-grey. */
    uint32_t thumb_size = 0;
    const uint8_t *thumbnail = NULL;
    if (stfs_len >= 0x171A) {
        thumb_size = fci_pred_u32be(stfs_data + 0x1712);
        if (thumb_size && 0x171A + (size_t)thumb_size <= stfs_len)
            thumbnail = stfs_data + 0x171A;
    }
    uint8_t *shot = malloc(SCREENSHOT_SIZE);
    if (!shot) {
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "out of memory";
        return FCI_PRED_ERR_OOM;
    }
    make_screenshot(fc2.data, fc2.len, thumbnail, thumbnail ? (size_t)thumb_size : 0, shot);
    /* The entries are in offset order; the last is the highest-offset entry.
     * Lay the screenshot in before it and shift that entry up by SCREENSHOT_SIZE. */
    uint32_t shot_off = entries[count - 1].offset;
    entries[count - 1].offset += SCREENSHOT_SIZE;
    pred_entry *more = realloc(entries, (size_t)(count + 1) * sizeof(pred_entry));
    if (!more) {
        free(shot);
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "out of memory";
        return FCI_PRED_ERR_OOM;
    }
    entries = more;
    entries[count].offset = shot_off;
    entries[count].size = SCREENSHOT_SIZE;
    entries[count].hash = entry_key(map_id, "screenshot.xbt");
    entries[count].payload = shot;
    entries[count].payload_len = SCREENSHOT_SIZE;
    count++;
    new_off += SCREENSHOT_SIZE;

    /* Size check after the screenshot (matches Python's check_size). The
     * screenshot payload is entries[count-1].payload, so the loop below frees it. */
    if (new_off > MAP_SIZE && !allow_oversize) {
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "map data exceeds 0x1F0000";
        return FCI_PRED_ERR_LOGIC;
    }

    /* Sort back to hash order for the FAT (matches Python's entry order) */
    for (uint32_t i = 1; i < count; i++) {
        pred_entry key = entries[i];
        int j = (int)i - 1;
        while (j >= 0 && entries[j].hash > key.hash) {
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }

    /* Build .dat */
    size_t dat_size = new_off < MAP_SIZE ? MAP_SIZE : new_off;
    uint8_t *dat = malloc(dat_size);
    if (!dat) {
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "out of memory";
        return FCI_PRED_ERR_OOM;
    }
    memset(dat, PAD_BYTE, dat_size);
    for (uint32_t k = 0; k < count; k++)
        memcpy(dat + entries[k].offset, entries[k].payload, entries[k].payload_len);

    /* Build FAT with fit_to_map_size: extend the last entry (highest offset)
       so off+size == MAP_SIZE, matching the Evolution samples. */
    size_t fat_size = 8 + count * 12;
    uint8_t *fat = malloc(fat_size);
    if (!fat) {
        free(dat);
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "out of memory";
        return FCI_PRED_ERR_OOM;
    }
    memcpy(fat, "DAT2", 4);
    memcpy(fat + 4, &count, 4);

    /* Find the entry with the highest offset (last in offset order) */
    uint32_t last_off = 0;
    for (uint32_t k = 0; k < count; k++)
        if (entries[k].offset > last_off)
            last_off = entries[k].offset;

    for (uint32_t k = 0; k < count; k++) {
        uint32_t sz;
        if (entries[k].offset == last_off && dat_size == MAP_SIZE)
            sz = MAP_SIZE - entries[k].offset; /* extend to fill */
        else
            sz = (uint32_t)entries[k].payload_len;
        memcpy(fat + 8 + k * 12, &entries[k].offset, 4);
        memcpy(fat + 8 + k * 12 + 4, &sz, 4);
        memcpy(fat + 8 + k * 12 + 8, &entries[k].hash, 4);
    }

    /* Compute save folder name */
    char save[13];
    save_folder_name(stfs_data, stfs_len, save);

    /* Build the output file list */
    pred_outfile *files = malloc(6 * sizeof(pred_outfile));
    if (!files) {
        free(dat);
        free(fat);
        for (uint32_t k = 0; k < count; k++)
            free(entries[k].payload);
        free(entries);
        fci_pred_buf_free(&fc2);
        fci_pred_stfs_free(&stfs_pkg);
        *out_reason = "out of memory";
        return FCI_PRED_ERR_OOM;
    }
    int nf = 0;

    /* 1. <id>.dat */
    snprintf(files[nf].relpath, sizeof(files[nf].relpath), "%s/%s/%s.dat", save, map_id, map_id);
    files[nf].data = dat;
    dat = NULL;
    files[nf].len = dat_size;
    nf++;

    /* 2. <id>.fat */
    snprintf(files[nf].relpath, sizeof(files[nf].relpath), "%s/%s/%s.fat", save, map_id, map_id);
    files[nf].data = fat;
    fat = NULL;
    files[nf].len = fat_size;
    nf++;

    /* 3. <id>.dat.sig */
    uint8_t sig[40];
    make_sig(files[nf - 2].data, files[nf - 2].len, sig);
    snprintf(files[nf].relpath, sizeof(files[nf].relpath), "%s/%s/%s.dat.sig", save, map_id, map_id);
    files[nf].data = malloc(40);
    memcpy(files[nf].data, sig, 40);
    files[nf].len = 40;
    nf++;

    /* 4. <id>.fat.sig */
    make_sig(files[nf - 2].data, files[nf - 2].len, sig);
    snprintf(files[nf].relpath, sizeof(files[nf].relpath), "%s/%s/%s.fat.sig", save, map_id, map_id);
    files[nf].data = malloc(40);
    memcpy(files[nf].data, sig, 40);
    files[nf].len = 40;
    nf++;

    /* 5. SaveMeta.xbx */
    fci_pred_buf sm;
    fci_pred_buf_init(&sm);
    make_save_meta(display, map_id, &sm);
    size_t sm_len = sm.len;
    snprintf(files[nf].relpath, sizeof(files[nf].relpath), "%s/SaveMeta.xbx", save);
    files[nf].data = fci_pred_buf_take(&sm);
    files[nf].len = sm_len;
    nf++;

    /* 6. SaveImage.xbx */
    fci_pred_buf si;
    fci_pred_buf_init(&si);
    make_save_image(&si);
    size_t si_len = si.len;
    snprintf(files[nf].relpath, sizeof(files[nf].relpath), "%s/SaveImage.xbx", save);
    files[nf].data = fci_pred_buf_take(&si);
    files[nf].len = si_len;
    nf++;

    /* Cleanup */
    for (uint32_t k = 0; k < count; k++)
        free(entries[k].payload);
    free(entries);
    fci_pred_buf_free(&fc2);
    fci_pred_stfs_free(&stfs_pkg);

    *out_files = files;
    *out_nfiles = nf;
    return FCI_PRED_OK;
}

/* --- public API --- */

/* Free the output files from fci_pred_convert */
void fci_pred_convert_free_files(pred_outfile *files, int nfiles)
{
    if (!files)
        return;
    for (int i = 0; i < nfiles; i++)
        free(files[i].data);
    free(files);
}

/* Convert one Predator package (STFS or zip) to in-memory output files.
 *
 * pkg_data: raw bytes of the .zip file or bare STFS package
 * pkg_len:  length in bytes
 * allow_oversize: allow .dat > 0x1F0000
 * out_files: on success, points to an array of pred_outfile
 * out_nfiles: on success, the number of files
 * out_reason: on failure, a static string describing the error
 *
 * Returns 0 on success, negative on failure.
 * Caller must call fci_pred_convert_free_files() to release the output. */
int fci_pred_convert(const uint8_t *pkg_data, size_t pkg_len, int allow_oversize, pred_outfile **out_files,
                     int *out_nfiles, const char **out_reason)
{
    *out_files = NULL;
    *out_nfiles = 0;
    *out_reason = NULL;

    /* Try STFS first */
    fci_pred_stfs_pkg test_pkg;
    memset(&test_pkg, 0, sizeof(test_pkg));
    if (fci_pred_stfs_read(pkg_data, pkg_len, &test_pkg) == FCI_PRED_OK) {
        fci_pred_stfs_free(&test_pkg);
        return convert_stfs_to_files(pkg_data, pkg_len, allow_oversize, out_files, out_nfiles, out_reason);
    }

    /* Try zip */
    fci_pred_zip zip;
    if (fci_pred_zip_read(pkg_data, pkg_len, &zip) != FCI_PRED_OK) {
        *out_reason = "not a valid STFS package or zip";
        return FCI_PRED_ERR_FORMAT;
    }

    /* Find the first file entry whose bytes start with "CON " (the STFS package).
     * Non-package entries (e.g. a .txt readme beside the package) are skipped. */
    int stfs_idx = -1;
    for (int i = 0; i < zip.n_entries; i++) {
        size_t nl = strlen(zip.entries[i].name);
        if (nl == 0 || zip.entries[i].name[nl - 1] == '/')
            continue;
        fci_pred_buf eb;
        fci_pred_buf_init(&eb);
        if (fci_pred_zip_extract(&zip, &zip.entries[i], &eb) != FCI_PRED_OK) {
            fci_pred_buf_free(&eb);
            continue;
        }
        int is_pkg = (eb.len >= 4 && memcmp(eb.data, "CON ", 4) == 0);
        if (is_pkg) {
            stfs_idx = i;
            fci_pred_buf_free(&eb);
            break;
        }
        fci_pred_buf_free(&eb);
    }
    if (stfs_idx < 0) {
        fci_pred_zip_free(&zip);
        *out_reason = "zip has no file entries";
        return FCI_PRED_ERR_FORMAT;
    }

    fci_pred_buf stfs_buf;
    fci_pred_buf_init(&stfs_buf);
    if (fci_pred_zip_extract(&zip, &zip.entries[stfs_idx], &stfs_buf) != FCI_PRED_OK) {
        fci_pred_buf_free(&stfs_buf);
        fci_pred_zip_free(&zip);
        *out_reason = "cannot extract STFS from zip";
        return FCI_PRED_ERR_FORMAT;
    }
    fci_pred_zip_free(&zip);

    int rc = convert_stfs_to_files(stfs_buf.data, stfs_buf.len, allow_oversize, out_files, out_nfiles,
                                   out_reason);
    free(stfs_buf.data);
    return rc;
}

/* List the packages inside a zip (file entries whose bytes start with "CON ").
 * Returns 0 on success. *out_npkgs is the number of packages.
 * *out_pkgs points to an array of {offset, len} for each package.
 * Caller must free *out_pkgs. */
int fci_pred_zip_list_packages(const uint8_t *data, size_t len, fci_pred_zip_pkg **out_pkgs, int *out_npkgs)
{
    *out_pkgs = NULL;
    *out_npkgs = 0;

    fci_pred_zip zip;
    if (fci_pred_zip_read(data, len, &zip) != FCI_PRED_OK)
        return FCI_PRED_ERR_FORMAT;

    int npkgs = 0;
    fci_pred_zip_pkg *pkgs = malloc(zip.n_entries * sizeof(fci_pred_zip_pkg));
    if (!pkgs) {
        fci_pred_zip_free(&zip);
        return FCI_PRED_ERR_OOM;
    }

    for (int i = 0; i < zip.n_entries; i++) {
        size_t nl = strlen(zip.entries[i].name);
        if (nl == 0 || zip.entries[i].name[nl - 1] == '/')
            continue; /* skip directory entries */

        fci_pred_buf buf;
        fci_pred_buf_init(&buf);
        if (fci_pred_zip_extract(&zip, &zip.entries[i], &buf) != FCI_PRED_OK) {
            fci_pred_buf_free(&buf);
            continue;
        }

        /* Check for STFS magic "CON " */
        if (buf.len >= 4 && memcmp(buf.data, "CON ", 4) == 0) {
            size_t plen = buf.len;
            pkgs[npkgs].data = fci_pred_buf_take(&buf);
            pkgs[npkgs].len = plen;
            npkgs++;
        } else {
            fci_pred_buf_free(&buf);
        }
    }

    fci_pred_zip_free(&zip);
    *out_pkgs = pkgs;
    *out_npkgs = npkgs;
    return FCI_PRED_OK;
}

/* Free the package list from fci_pred_zip_list_packages */
void fci_pred_zip_free_packages(fci_pred_zip_pkg *pkgs, int npkgs)
{
    if (!pkgs)
        return;
    for (int i = 0; i < npkgs; i++)
        free(pkgs[i].data);
    free(pkgs);
}
