/* LZMA1 decoder for the "alone" container (docs/rendering.md, Predator water). The whole output is the
 * window, so matches copy from out itself. */
#include "fci_lzma.h"

#include <stdlib.h>

enum {
    kStates = 12,
    kPosMax = 16,
    kLenLow = 8,
    kLenHigh = 256,
    kEndPosModel = 14,
    kFullDist = 128,
    kAlign = 16
};

typedef uint16_t prob;

typedef struct {
    const uint8_t *p, *end;
    uint32_t range, code;
    int bad; /* set on input overrun */
} rc_t;

static void rc_norm(rc_t *rc)
{
    if (rc->range < (1u << 24)) {
        rc->range <<= 8;
        if (rc->p < rc->end)
            rc->code = (rc->code << 8) | *rc->p++;
        else {
            rc->code <<= 8;
            rc->bad = 1;
        }
    }
}

static unsigned rc_bit(rc_t *rc, prob *pr)
{
    uint32_t bound;
    rc_norm(rc);
    bound = (rc->range >> 11) * *pr;
    if (rc->code < bound) {
        rc->range = bound;
        *pr += (2048 - *pr) >> 5;
        return 0;
    }
    rc->range -= bound;
    rc->code -= bound;
    *pr -= *pr >> 5;
    return 1;
}

static unsigned rc_direct(rc_t *rc, int n)
{
    unsigned v = 0;
    while (n--) {
        rc_norm(rc);
        rc->range >>= 1;
        if (rc->code >= rc->range) {
            rc->code -= rc->range;
            v = (v << 1) | 1;
        } else
            v <<= 1;
    }
    return v;
}

/* MSB-first bit tree of n bits; probs[1 .. 2^n - 1] */
static unsigned tree(rc_t *rc, prob *probs, int n)
{
    unsigned m = 1;
    for (int i = 0; i < n; i++)
        m = (m << 1) | rc_bit(rc, &probs[m]);
    return m - (1u << n);
}

/* LSB-first bit tree (distance footer and align bits) */
static unsigned tree_rev(rc_t *rc, prob *probs, int n)
{
    unsigned m = 1, v = 0;
    for (int i = 0; i < n; i++) {
        unsigned b = rc_bit(rc, &probs[m]);
        m = (m << 1) | b;
        v |= b << i;
    }
    return v;
}

typedef struct {
    prob choice, choice2, low[kPosMax][kLenLow], mid[kPosMax][kLenLow], high[kLenHigh];
} len_t;

static unsigned len_dec(rc_t *rc, len_t *l, unsigned ps)
{
    if (!rc_bit(rc, &l->choice))
        return tree(rc, l->low[ps], 3);
    if (!rc_bit(rc, &l->choice2))
        return 8 + tree(rc, l->mid[ps], 3);
    return 16 + tree(rc, l->high, 8);
}

typedef struct {
    prob is_match[kStates][kPosMax], is_rep[kStates], is_g0[kStates], is_g1[kStates], is_g2[kStates];
    prob is_rep0_long[kStates][kPosMax], slot[4][64], special[kFullDist], align[kAlign];
    len_t len, rep_len;
} model_t;

static void fill(prob *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = 1024;
}

int fci_lzma_alone_decode(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len)
{
    unsigned lc, lp, pb, state = 0;
    uint32_t rep[4] = {0, 0, 0, 0};
    uint64_t size = 0;
    size_t pos = 0;
    model_t *m;
    prob *lit;
    rc_t rc;
    int ret = 1;
    if (in_len < 13 + 5 || in[0] >= 9 * 5 * 5)
        return 1;
    lc = in[0] % 9;
    lp = (in[0] / 9) % 5;
    pb = in[0] / 45;
    for (int i = 7; i >= 0; i--)
        size = (size << 8) | in[5 + i];
    if (size != out_len) /* the archive always records the size; no end-marker streams */
        return 1;
    m = malloc(sizeof *m);
    lit = malloc(sizeof(prob) * (0x300u << (lc + lp)));
    if (!m || !lit)
        goto done;
    fill((prob *)m, sizeof *m / sizeof(prob));
    fill(lit, 0x300u << (lc + lp));
    rc.p = in + 13;
    rc.end = in + in_len;
    rc.range = 0xFFFFFFFFu;
    rc.code = 0;
    rc.bad = 0;
    if (*rc.p++ != 0) /* the first range-coder byte is always 0 */
        goto done;
    for (int i = 0; i < 4; i++)
        rc.code = (rc.code << 8) | *rc.p++;

    while (pos < out_len && !rc.bad) {
        unsigned ps = (unsigned)pos & ((1u << pb) - 1);
        if (!rc_bit(&rc, &m->is_match[state][ps])) {
            unsigned prev = pos ? out[pos - 1] : 0;
            prob *p = lit + 0x300u * ((((unsigned)pos & ((1u << lp) - 1)) << lc) + (prev >> (8 - lc)));
            unsigned sym = 1;
            if (state >= 7) { /* after a match: the byte at rep0 steers the first differing bit */
                unsigned mb = out[pos - rep[0] - 1];
                do {
                    unsigned mbit = (mb >> 7) & 1, b;
                    mb <<= 1;
                    b = rc_bit(&rc, &p[((1 + mbit) << 8) + sym]);
                    sym = (sym << 1) | b;
                    if (b != mbit)
                        break;
                } while (sym < 0x100);
            }
            while (sym < 0x100)
                sym = (sym << 1) | rc_bit(&rc, &p[sym]);
            out[pos++] = (uint8_t)sym;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        unsigned len;
        if (rc_bit(&rc, &m->is_rep[state])) {
            if (pos == 0)
                goto done;
            if (!rc_bit(&rc, &m->is_g0[state])) {
                if (!rc_bit(&rc, &m->is_rep0_long[state][ps])) { /* short rep: one byte from rep0 */
                    state = state < 7 ? 9 : 11;
                    out[pos] = out[pos - rep[0] - 1];
                    pos++;
                    continue;
                }
            } else {
                uint32_t d;
                if (!rc_bit(&rc, &m->is_g1[state])) {
                    d = rep[1];
                } else {
                    if (!rc_bit(&rc, &m->is_g2[state])) {
                        d = rep[2];
                    } else {
                        d = rep[3];
                        rep[3] = rep[2];
                    }
                    rep[2] = rep[1];
                }
                rep[1] = rep[0];
                rep[0] = d;
            }
            len = len_dec(&rc, &m->rep_len, ps);
            state = state < 7 ? 8 : 11;
        } else {
            unsigned slot;
            rep[3] = rep[2];
            rep[2] = rep[1];
            rep[1] = rep[0];
            len = len_dec(&rc, &m->len, ps);
            state = state < 7 ? 7 : 10;
            slot = tree(&rc, m->slot[len < 4 ? len : 3], 6);
            if (slot < 4) {
                rep[0] = slot;
            } else {
                unsigned bits = (slot >> 1) - 1;
                uint32_t d = (2 | (slot & 1)) << bits;
                if (slot < kEndPosModel) {
                    d += tree_rev(&rc, m->special + d - slot - 1, (int)bits);
                } else {
                    d += rc_direct(&rc, (int)bits - 4) << 4;
                    d += tree_rev(&rc, m->align, 4);
                }
                if (d == 0xFFFFFFFFu) /* end marker: not expected with a known size */
                    goto done;
                rep[0] = d;
            }
        }
        len += 2;
        if (rep[0] >= pos || len > out_len - pos)
            goto done;
        for (unsigned i = 0; i < len; i++, pos++)
            out[pos] = out[pos - rep[0] - 1];
    }
    ret = (pos == out_len && !rc.bad) ? 0 : 1;
done:
    free(m);
    free(lit);
    return ret;
}
