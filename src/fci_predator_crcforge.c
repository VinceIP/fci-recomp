/* CRC-32 (zlib) forge: run the register backwards over a known suffix, and
 * solve a string that reaches a given register. Ported from tools/crcforge.py.
 *
 * Uses fci_tw_crc32 from fci_turn_wire.c for the forward CRC. */
#include "fci_predator_common.h"
#include "fci_turn_wire.h"
#include <string.h>

/* The CRC-32 table (zlib/IEEE, reflected). */
static uint32_t s_tab[256];
static int s_tab_init = 0;

#define POLY 0xEDB88320u

static void crc_tab_init(void)
{
    if (s_tab_init)
        return;
    for (int i = 0; i < 256; i++) {
        uint32_t c = (uint32_t)i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ POLY : (c >> 1);
        s_tab[i] = c;
    }
    s_tab_init = 1;
}

/* TOP: top byte -> table index (top bytes are unique in the CRC table). */
static int s_top[256];
static void crc_top_init(void)
{
    crc_tab_init();
    memset(s_top, -1, sizeof(s_top));
    for (int i = 0; i < 256; i++)
        s_top[s_tab[i] >> 24] = i;
}

uint32_t fci_pred_crc_fwd(uint32_t state, const uint8_t *data, int len)
{
    crc_tab_init();
    for (int i = 0; i < len; i++)
        state = (state >> 8) ^ s_tab[(state ^ data[i]) & 0xFF];
    return state;
}

uint32_t fci_pred_crc_back(uint32_t state, const uint8_t *data, int len)
{
    crc_top_init();
    for (int i = len - 1; i >= 0; i--) {
        int idx = s_top[state >> 24];
        if (idx < 0)
            return 0; /* should not happen with a valid table */
        state = ((state ^ s_tab[idx]) << 8 | (uint32_t)(idx ^ data[i])) & 0xFFFFFFFFu;
    }
    return state;
}

uint32_t fci_pred_crc_state_before(uint32_t crc, const uint8_t *suffix, int suffix_len)
{ return fci_pred_crc_back(crc ^ 0xFFFFFFFFu, suffix, suffix_len); }

/* GF(2) gaussian elimination over the 32-bit register.
 * cols[k] = (free_pos[k/3], bit=k%3, value)
 * Solves for the bit combo that makes fwd(prefix_state, template) == target. */
int fci_pred_crc_forge(uint32_t prefix_state, uint8_t *tmpl, int tlen, const int *free_pos, int nfree,
                       uint32_t target)
{
    int ncols = nfree * 3;
    /* base: set all free positions to '0' */
    uint8_t base[512];
    if (tlen > (int)sizeof(base))
        return 0;
    memcpy(base, tmpl, tlen);
    for (int i = 0; i < nfree; i++)
        base[free_pos[i]] = 0x30;

    uint32_t s0 = fci_pred_crc_fwd(prefix_state, base, tlen);

    /* column vectors: flipping bit `bit` of position `p` changes the CRC by `val` */
    uint32_t col_val[96]; /* max 32 free positions * 3 bits = 96 columns */
    if (ncols > 96)
        return 0;
    int col_pos[96];
    int col_bit[96];
    for (int k = 0; k < ncols; k++) {
        int p = free_pos[k / 3];
        int bit = k % 3;
        col_pos[k] = p;
        col_bit[k] = bit;
        uint8_t t[512];
        if (tlen > (int)sizeof(t))
            return 0;
        memcpy(t, base, tlen);
        t[p] ^= (uint8_t)(1 << bit);
        col_val[k] = fci_pred_crc_fwd(prefix_state, t, tlen) ^ s0;
    }

    uint32_t want = s0 ^ target;
    uint32_t piv_val[32];
    memset(piv_val, 0, sizeof(piv_val));

    /* Redo with uint64_t masks (up to 64 columns; we have at most 33*3=99,
     * but in practice nfree=11 so ncols=33, which fits in a uint64_t). */
    {
        uint64_t piv_mask64[32];
        memset(piv_mask64, 0, sizeof(piv_mask64));
        int have_piv[32];
        memset(have_piv, 0, sizeof(have_piv));

        for (int k = 0; k < ncols; k++) {
            uint32_t v = col_val[k];
            uint64_t m = 1ULL << k;
            for (int bp = 31; bp >= 0; bp--) {
                if (((v >> bp) & 1) == 0)
                    continue;
                if (have_piv[bp]) {
                    v ^= piv_val[bp];
                    m ^= piv_mask64[bp];
                } else {
                    piv_val[bp] = v;
                    piv_mask64[bp] = m;
                    have_piv[bp] = 1;
                    break;
                }
            }
        }

        uint32_t r = want;
        uint64_t combo = 0;
        for (int bp = 31; bp >= 0; bp--) {
            if (((r >> bp) & 1) == 0)
                continue;
            if (!have_piv[bp])
                return 0; /* unsolvable */
            r ^= piv_val[bp];
            combo ^= piv_mask64[bp];
        }

        /* apply the combo to the template */
        for (int k = 0; k < ncols; k++) {
            if ((combo >> k) & 1)
                tmpl[col_pos[k]] ^= (uint8_t)(1 << col_bit[k]);
        }

        /* verify */
        if (fci_pred_crc_fwd(prefix_state, tmpl, tlen) != target)
            return 0;
        return 1;
    }
}
