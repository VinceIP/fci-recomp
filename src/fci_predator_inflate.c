/* RFC 1951 DEFLATE inflate, hand-written. See fci_predator_inflate.h. */
#include "fci_predator_inflate.h"

#include <string.h>

#define MAXBITS 15
#define WINDOW  0x8000 /* 32 KiB sliding window */

/* a Huffman table for the bit-reversed deflate format. The decoder accumulates
 * the code LSB-first; the code values are the bit-reversal of the natural
 * canonical codes, so they are not contiguous and the simple count+first walk
 * does not apply. Instead a direct table maps the accumulated value to the
 * symbol: entry e is (len << 9) | sym, filled for every extension of a code so
 * that a lookup at the code's exact length matches. len is 0 for unused slots. */
typedef struct {
    uint16_t t[1 << MAXBITS]; /* (len << 9) | sym ; len 0 = unused */
} huff_t;

/* --- the bit reader (LSB-first) ---
 * The stream may end mid-byte (a final block's last code need not fill the
 * byte), so the reader tracks the byte position separately: it refills the
 * accumulator only while there is a whole byte left at the position, and a
 * request for more bits than the partial byte holds is input exhaustion. */
typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    uint32_t acc;
    int nbits;
    size_t bitpos; /* total bits consumed from the start of the stream */
} bits_t;

static int bits_refill(bits_t *b)
{
    while (b->nbits < 24 && b->p + 1 <= b->end) {
        b->acc |= (uint32_t)*b->p++ << b->nbits;
        b->nbits += 8;
    }
    return 1;
}

static int bits_get(bits_t *b, int n, uint32_t *out)
{
    bits_refill(b);
    if (b->nbits < n)
        return 0; /* ran out of input */
    *out = b->acc & ((1u << n) - 1u);
    b->acc >>= n;
    b->nbits -= n;
    b->bitpos += (size_t)n;
    return 1;
}

/* skip to the next byte boundary (the stored-block header padding); 0 on
 * input exhaustion. On return the bit position is a multiple of 8 and p is on
 * a byte boundary. */
static int bits_align(bits_t *b)
{
    size_t rem = b->bitpos % 8;
    if (rem == 0)
        return 1;
    uint32_t dummy;
    return bits_get(b, (int)(8 - rem), &dummy);
}

/* decode one symbol; 1 on success, 0 on input exhaustion, -1 on a corrupt
 * stream (bits exhausted the table with no match). */
static int huff_decode(bits_t *b, const huff_t *h, int *sym)
{
    uint32_t code = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        uint32_t bit;
        if (!bits_get(b, 1, &bit))
            return 0;
        code |= bit << (len - 1);
        uint16_t e = h->t[code];
        if ((e >> 9) == len) {
            *sym = e & 0x1FF;
            return 1;
        }
    }
    return -1;
}

/* reverse the low n bits of v */
static uint32_t revbits(uint32_t v, int n)
{
    uint32_t r = 0;
    for (int k = 0; k < n; k++)
        if (v & (1u << k))
            r |= 1u << (n - 1 - k);
    return r;
}

/* build a Huffman table from code lengths; returns 0 on a bad table. The code
 * values are the bit-reversal of the natural canonical codes (deflate stores
 * bits LSB-first), so the table is filled by the reversed value with every
 * higher-bit extension mapped to the same symbol. */
static int huff_build(huff_t *h, const int *length, int n)
{
    memset(h->t, 0, sizeof(h->t));
    int count[MAXBITS + 1] = {0};
    for (int i = 0; i < n; i++)
        count[length[i]]++;
    if (count[0] == n)
        return 0; /* no codes at all */
    /* canonical check: the counts must leave no gaps */
    int left = 1;
    for (int len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= count[len];
        if (left < 0)
            return 0;
    }
    /* natural canonical code values, then reverse each */
    uint32_t code = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        for (int i = 0; i < n; i++) {
            if (length[i] != len)
                continue;
            uint32_t rc = revbits(code, len);
            uint32_t ext = 1u << (MAXBITS - len);
            for (uint32_t e = 0; e < ext; e++)
                h->t[rc | (e << len)] = (uint16_t)((len << 9) | i);
            code++;
        }
        code <<= 1;
    }
    return 1;
}

/* --- the fixed tables (RFC 1951 3.2.6) --- */
static void fixed_lit(huff_t *h)
{
    int len[288];
    for (int i = 0; i < 288; i++)
        len[i] = (i < 144) ? 8 : (i < 256) ? 9 : (i < 280) ? 7 : 8;
    huff_build(h, len, 288);
}

static void fixed_dist(huff_t *h)
{
    int len[32];
    for (int i = 0; i < 32; i++)
        len[i] = 5;
    huff_build(h, len, 32);
}

/* --- the length and distance base tables (RFC 1951 3.2.5) --- */
static const int LEN_BASE[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const int LEN_EXTRA[29]
        = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const int DIST_BASE[30]
        = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
           193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const int DIST_EXTRA[30]
        = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

/* the order the dynamic header's code-length code lengths are stored in */
static const int CL_ORDER[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

/* the Huffman tables are 64 KiB each; keep them off the caller's stack. Inflate is
 * called sequentially (the CLI and the importer do not run it concurrently), so
 * file-scope storage is safe. */
static huff_t s_lit, s_dist, s_clh;
static uint8_t s_window[WINDOW]; /* 32 KiB sliding window */

int fci_pred_inflate(const uint8_t *in, size_t inlen, uint8_t *out, size_t outcap, size_t *outlen)
{
    bits_t b = {in, in + inlen, 0, 0, 0};
    uint8_t *window = s_window;
    size_t wpos = 0; /* write position in the window == current output position mod WINDOW */
    size_t produced = 0;
    *outlen = 0;
    huff_t *lit = &s_lit, *dist = &s_dist;

    for (;;) {
        uint32_t final, btype;
        if (!bits_get(&b, 1, &final))
            return FCI_PRED_INFLATE_SHORT;
        if (!bits_get(&b, 2, &btype))
            return FCI_PRED_INFLATE_SHORT;

        if (btype == 3)
            return FCI_PRED_INFLATE_BAD; /* reserved */

        if (btype == 0) {
            /* stored: skip to the next byte boundary, then len/nlen. The data
             * starts at the byte boundary the bit position now marks; use
             * bitpos (not p, which the refill has run ahead of). */
            uint32_t len, nlen;
            if (!bits_align(&b))
                return FCI_PRED_INFLATE_SHORT;
            if (!bits_get(&b, 16, &len) || !bits_get(&b, 16, &nlen))
                return FCI_PRED_INFLATE_SHORT;
            if ((len ^ 0xFFFFu) != nlen)
                return FCI_PRED_INFLATE_BAD;
            const uint8_t *data = in + b.bitpos / 8;
            if (b.bitpos / 8 + len > inlen)
                return FCI_PRED_INFLATE_SHORT;
            for (uint32_t i = 0; i < len; i++) {
                if (produced >= outcap)
                    return FCI_PRED_INFLATE_NOSPACE;
                out[produced++] = data[i];
                window[wpos++ & (WINDOW - 1)] = data[i];
            }
            /* resync the bit reader: the data was copied straight from the
             * input, so the accumulator (refilled with data bytes) is stale */
            b.p = data + len;
            b.acc = 0;
            b.nbits = 0;
            b.bitpos += len * 8;
        } else {
            if (btype == 1) {
                fixed_lit(lit);
                fixed_dist(dist);
            } else {
                /* dynamic: read the code-length alphabet */
                uint32_t hlit, hdist, hclen;
                if (!bits_get(&b, 5, &hlit) || !bits_get(&b, 5, &hdist) || !bits_get(&b, 4, &hclen))
                    return FCI_PRED_INFLATE_SHORT;
                int nlit = 257 + hlit;
                int ndist = 1 + hdist;
                int nclen = 4 + hclen;
                int cl_len[19] = {0};
                for (int i = 0; i < nclen; i++) {
                    uint32_t v;
                    if (!bits_get(&b, 3, &v))
                        return FCI_PRED_INFLATE_SHORT;
                    cl_len[CL_ORDER[i]] = (int)v;
                }
                if (!huff_build(&s_clh, cl_len, 19))
                    return FCI_PRED_INFLATE_BAD;
                int all_len[288 + 32] = {0};
                int n = nlit + ndist;
                while (n > 0) {
                    int s;
                    int r = huff_decode(&b, &s_clh, &s);
                    if (r <= 0)
                        return r < 0 ? FCI_PRED_INFLATE_BAD : FCI_PRED_INFLATE_SHORT;
                    int idx = nlit + ndist - n; /* number of code lengths written so far */
                    if (s < 16) {
                        all_len[idx] = s;
                        n--;
                    } else if (s == 16) {
                        /* repeat the previous length 3-6 times */
                        uint32_t v;
                        if (!bits_get(&b, 2, &v))
                            return FCI_PRED_INFLATE_SHORT;
                        int rep = 3 + (int)v;
                        if (idx == 0 || n < rep)
                            return FCI_PRED_INFLATE_BAD;
                        int prev = all_len[idx - 1];
                        for (int i = 0; i < rep; i++)
                            all_len[idx + i] = prev;
                        n -= rep;
                    } else if (s == 17) {
                        /* repeat zero 3-10 times */
                        uint32_t v;
                        if (!bits_get(&b, 3, &v))
                            return FCI_PRED_INFLATE_SHORT;
                        int rep = 3 + (int)v;
                        if (n < rep)
                            return FCI_PRED_INFLATE_BAD;
                        for (int i = 0; i < rep; i++)
                            all_len[idx + i] = 0;
                        n -= rep;
                    } else { /* s == 18 */
                        /* repeat zero 11-138 times */
                        uint32_t v;
                        if (!bits_get(&b, 7, &v))
                            return FCI_PRED_INFLATE_SHORT;
                        int rep = 11 + (int)v;
                        if (n < rep)
                            return FCI_PRED_INFLATE_BAD;
                        for (int i = 0; i < rep; i++)
                            all_len[idx + i] = 0;
                        n -= rep;
                    }
                }
                if (!huff_build(lit, all_len, nlit) || !huff_build(dist, all_len + nlit, ndist))
                    return FCI_PRED_INFLATE_BAD;
            }

            /* decode literals and length/distance pairs until the end code (256) */
            for (;;) {
                int s;
                int r = huff_decode(&b, lit, &s);
                if (r <= 0)
                    return r < 0 ? FCI_PRED_INFLATE_BAD : FCI_PRED_INFLATE_SHORT;
                if (s < 256) {
                    if (produced >= outcap)
                        return FCI_PRED_INFLATE_NOSPACE;
                    out[produced++] = (uint8_t)s;
                    window[wpos++ & (WINDOW - 1)] = (uint8_t)s;
                } else if (s == 256) {
                    break;
                } else {
                    s -= 257;
                    if (s < 0 || s > 28)
                        return FCI_PRED_INFLATE_BAD;
                    uint32_t len = LEN_BASE[s];
                    if (LEN_EXTRA[s]) {
                        uint32_t v;
                        if (!bits_get(&b, LEN_EXTRA[s], &v))
                            return FCI_PRED_INFLATE_SHORT;
                        len += v;
                    }
                    int ds;
                    r = huff_decode(&b, dist, &ds);
                    if (r <= 0)
                        return r < 0 ? FCI_PRED_INFLATE_BAD : FCI_PRED_INFLATE_SHORT;
                    if (ds < 0 || ds > 29)
                        return FCI_PRED_INFLATE_BAD;
                    uint32_t d = DIST_BASE[ds];
                    if (DIST_EXTRA[ds]) {
                        uint32_t v;
                        if (!bits_get(&b, DIST_EXTRA[ds], &v))
                            return FCI_PRED_INFLATE_SHORT;
                        d += v;
                    }
                    if (d > produced)
                        return FCI_PRED_INFLATE_BAD; /* distance reaches before the start */
                    if (produced + len > outcap)
                        return FCI_PRED_INFLATE_NOSPACE;
                    /* copy len bytes from d back (may overlap: byte-by-byte) */
                    for (uint32_t i = 0; i < len; i++) {
                        uint8_t c = window[(wpos - d) & (WINDOW - 1)];
                        out[produced++] = c;
                        window[wpos++ & (WINDOW - 1)] = c;
                    }
                }
            }
        }

        if (final)
            break;
    }

    /* a valid stream ends with at most 7 padding bits: a whole trailing byte
     * (or more) means the input is not exactly the deflate stream. */
    if (inlen * 8 - b.bitpos >= 8)
        return FCI_PRED_INFLATE_BAD;

    *outlen = produced;
    return FCI_PRED_INFLATE_OK;
}
