/* Accept Instincts v0 XBG model resources in Evolution: the loader's header check and the
 * shape's collision-tree node decode both assume v1 layout (fci_xbg_compat.h). */
#include <stdio.h>

#include "recomp_types.h"
#include "fci_xbg_compat.h"

static uint32_t xbg_conversions;
static uint32_t xbg_shape_conversions;
static int xbg_logged;
static int xbg_shape_logged;
static int xbg_stream_warned;

#define XBG_RANGE_SLOTS 64
static struct {
    uint32_t lo, hi;
    int v0;
} xbg_ranges[XBG_RANGE_SLOTS];
static int xbg_range_count;

/* Evict overlapping ranges, then append. When full, drop the oldest (index 0) to make room:
 * a dropped v0 range would bring the crash back, so the newest entry always wins. */
static void xbg_range_add(uint32_t hdr, uint32_t size, int v0)
{
    uint32_t lo = hdr, hi = size > 0xFFFFFFFFu - hdr ? 0xFFFFFFFFu : hdr + size;
    int w = 0;
    for (int i = 0; i < xbg_range_count; i++) {
        if (lo < xbg_ranges[i].hi && xbg_ranges[i].lo < hi)
            continue;
        if (w != i)
            xbg_ranges[w] = xbg_ranges[i];
        w++;
    }
    xbg_range_count = w;
    if (xbg_range_count == XBG_RANGE_SLOTS) {
        for (int i = 0; i < XBG_RANGE_SLOTS - 1; i++)
            xbg_ranges[i] = xbg_ranges[i + 1];
        xbg_range_count--;
    }
    xbg_ranges[xbg_range_count].lo = lo;
    xbg_ranges[xbg_range_count].hi = hi;
    xbg_ranges[xbg_range_count].v0 = v0;
    xbg_range_count++;
}

/* -1: no range, 0: v1 range, 1: v0 range; *hi = the range's end. */
static int xbg_range_lookup(uint32_t addr, uint32_t *hi)
{
    for (int i = 0; i < xbg_range_count; i++)
        if (addr >= xbg_ranges[i].lo && addr < xbg_ranges[i].hi) {
            *hi = xbg_ranges[i].hi;
            return xbg_ranges[i].v0 ? 1 : 0;
        }
    return -1;
}

int fci_xbgcompat_migrate(uint32_t hdr_va)
{
    if (MEM32(hdr_va) != FCI_XBG_HDR_V0)
        return 0;
    MEM32(hdr_va) = FCI_XBG_HDR_V1;
    xbg_conversions++;
    if (!xbg_logged) {
        xbg_logged = 1;
        fprintf(stderr, "[FCI] instincts-maps: accepting Instincts model format v0\n");
        fflush(stderr);
    }
    return 1;
}

uint32_t fci_xbgcompat_conversions(void) { return xbg_conversions; }
uint32_t fci_xbgcompat_shape_conversions(void) { return xbg_shape_conversions; }

/* arg1 (g_esp+4) = resource header pointer, arg2 (g_esp+8) = size. */
void fci_prehook_001BA913(void)
{
    uint32_t hdr = MEM32(g_esp + 4);
    uint32_t size = MEM32(g_esp + 8);
    int was_v0 = (MEM32(hdr) == FCI_XBG_HDR_V0);
    xbg_range_add(hdr, size, was_v0);
    fci_xbgcompat_migrate(hdr);
}

/* d2 is the third dword of each 12-byte node; bits 6-13 are live in v0, must be clear in v1. */
static uint32_t xbg_patch_nodes(uint32_t stream_addr, uint32_t n)
{
    uint32_t node_base = stream_addr + 4;
    for (uint32_t i = 0; i < n; i++)
        MEM32(node_base + i * 12 + 8) &= ~0x3FC0u;
    return n;
}

/* arg1 (g_esp+4) = stream {u32 buf, u32 pos}; clear d2 bits 6-13 when in a v0 range. */
void fci_prehook_0030ED0B(void)
{
    uint32_t stream = MEM32(g_esp + 4);
    uint32_t addr = MEM32(stream) + MEM32(stream + 4);
    uint32_t hi = 0;
    int kind = xbg_range_lookup(addr, &hi);

    if (kind < 0) {
        if (!xbg_stream_warned) {
            xbg_stream_warned = 1;
            fprintf(stderr, "[FCI] instincts-maps: shape stream outside any XBG resource\n");
            fflush(stderr);
        }
        return;
    }
    if (kind == 0)
        return;

    /* the count comes from the map file: a damaged one must not write past its resource */
    uint32_t n = MEM32(addr);
    uint32_t room = hi - addr < 4 ? 0 : (hi - addr - 4) / 12;
    if (n > room) {
        fprintf(stderr, "[FCI] instincts-maps: shape node count %u exceeds its resource, clamped to %u\n", n,
                room);
        fflush(stderr);
        n = room;
    }
    xbg_patch_nodes(addr, n);
    xbg_shape_conversions++;
    if (!xbg_shape_logged) {
        xbg_shape_logged = 1;
        fprintf(stderr, "[FCI] instincts-maps: clearing v0 shape node count bits\n");
        fflush(stderr);
    }
}
