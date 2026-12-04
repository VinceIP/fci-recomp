/* Test driver for fci_xbg_compat: compiles natively with the shipping source so it
 * exercises the card's own code (guest VAs are offsets into a host buffer, as in game_log_test.c). */
#include <stdio.h>
#include <string.h>

#include "recomp_types.h"
#include "fci_xbg_compat.h"

static char guest[0x00100000];
ptrdiff_t g_xbox_mem_offset = (ptrdiff_t)guest;
uint32_t g_esp = 0x00010000u;

#define ARG1_VA 0x00010004u
#define ARG2_VA 0x00010008u
#define HDR_VA  0x00020000u
#define STRM_VA 0x00030000u
#define NODE_CNT_OFF 0x20u

static int nfail, ntotal;

static void put_hdr(uint32_t v) { MEM32(HDR_VA) = v; }

/* Record a resource range through the loader prehook. */
static void record_range(uint32_t hdr, uint32_t size, uint32_t version)
{
    MEM32(hdr) = version;
    MEM32(ARG1_VA) = hdr;
    MEM32(ARG2_VA) = size;
    fci_prehook_001BA913();
}

/* Point the stream at hdr+NODE_CNT_OFF and call the shape prehook. */
static void shape_load(uint32_t hdr)
{
    MEM32(STRM_VA)     = hdr + NODE_CNT_OFF;
    MEM32(STRM_VA + 4) = 0;
    MEM32(ARG1_VA) = STRM_VA;
    fci_prehook_0030ED0B();
}

/* Write n nodes with a given d2 at hdr+0x24. */
static void write_nodes(uint32_t hdr, uint32_t n, uint32_t d2_val)
{
    MEM32(hdr + NODE_CNT_OFF) = n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t b = hdr + 0x24 + i * 12;
        MEM32(b)     = 0x11111111;
        MEM32(b + 4) = 0x22222222;
        MEM32(b + 8) = d2_val;
    }
}

int main(int argc, char **argv)
{
    char logpath[256];
    if (argc > 1)
        snprintf(logpath, sizeof logpath, "%s", argv[1]);
    else
        snprintf(logpath, sizeof logpath, "xbg_compat_test.log");

    int capture_ok = 1;
    if (freopen(logpath, "w", stderr) == NULL)
    {
        capture_ok = 0;
        ntotal++;
        nfail++;
        printf("FAIL log capture: cannot open %s\n", logpath);
    }

    /* --- fci_xbgcompat_migrate --- */

    put_hdr(FCI_XBG_HDR_V0);
    ntotal++;
    if (fci_xbgcompat_migrate(HDR_VA) != 1 || MEM32(HDR_VA) != FCI_XBG_HDR_V1
        || fci_xbgcompat_conversions() != 1)
    { nfail++; printf("FAIL migrate v0: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions()); }
    else printf("ok   migrate v0: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions());

    put_hdr(FCI_XBG_HDR_V1);
    ntotal++;
    if (fci_xbgcompat_migrate(HDR_VA) != 0 || MEM32(HDR_VA) != FCI_XBG_HDR_V1
        || fci_xbgcompat_conversions() != 1)
    { nfail++; printf("FAIL migrate v1: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions()); }
    else printf("ok   migrate v1: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions());

    put_hdr(0x00000000u);
    ntotal++;
    if (fci_xbgcompat_migrate(HDR_VA) != 0 || MEM32(HDR_VA) != 0x00000000u
        || fci_xbgcompat_conversions() != 1)
    { nfail++; printf("FAIL migrate other: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions()); }
    else printf("ok   migrate other: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions());

    put_hdr(FCI_XBG_HDR_V0);
    ntotal++;
    if (fci_xbgcompat_migrate(HDR_VA) != 1 || MEM32(HDR_VA) != FCI_XBG_HDR_V1
        || fci_xbgcompat_conversions() != 2)
    { nfail++; printf("FAIL migrate v0 again: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions()); }
    else printf("ok   migrate v0 again: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions());

    /* --- loader prehook: records range and flips header --- */

    put_hdr(FCI_XBG_HDR_V0);
    MEM32(ARG1_VA) = HDR_VA;
    MEM32(ARG2_VA) = 0x100;
    ntotal++;
    fci_prehook_001BA913();
    if (MEM32(HDR_VA) != FCI_XBG_HDR_V1 || fci_xbgcompat_conversions() != 3)
    { nfail++; printf("FAIL prehook v0: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions()); }
    else printf("ok   prehook v0: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions());

    put_hdr(FCI_XBG_HDR_V1);
    ntotal++;
    fci_prehook_001BA913();
    if (MEM32(HDR_VA) != FCI_XBG_HDR_V1 || fci_xbgcompat_conversions() != 3)
    { nfail++; printf("FAIL prehook v1: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions()); }
    else printf("ok   prehook v1: hdr=%08x n=%u\n", MEM32(HDR_VA), fci_xbgcompat_conversions());

    /* --- shape Load prehook: d2 bits 6-13 clearing --- */

    #define HDR2_VA 0x00040000u
    record_range(HDR2_VA, 0x100, FCI_XBG_HDR_V0);
    write_nodes(HDR2_VA, 3, 0x7FFF);
    /* node 3 (beyond n): must not be patched */
    MEM32(HDR2_VA + 0x24 + 3 * 12 + 8) = 0x3FC0;

    ntotal++;
    shape_load(HDR2_VA);
    int ok = (fci_xbgcompat_shape_conversions() == 1);
    for (uint32_t i = 0; i < 3 && ok; i++)
        if (MEM32(HDR2_VA + 0x24 + i * 12 + 8) != 0x403F) ok = 0;
    if (MEM32(HDR2_VA + 0x24) != 0x11111111 || MEM32(HDR2_VA + 0x24 + 4) != 0x22222222) ok = 0;
    if (MEM32(HDR2_VA + 0x24 + 3 * 12 + 8) != 0x3FC0) ok = 0;
    if (!ok)
    { nfail++; printf("FAIL shape v0: d2[0]=%04x n=%u\n", MEM32(HDR2_VA + 0x2C), fci_xbgcompat_shape_conversions()); }
    else printf("ok   shape v0: bits 6-13 cleared, others kept, n nodes only\n");

    /* v1 stream untouched */
    #define HDR3_VA 0x00050000u
    record_range(HDR3_VA, 0x100, FCI_XBG_HDR_V1);
    write_nodes(HDR3_VA, 2, 0x7FFF);
    ntotal++;
    shape_load(HDR3_VA);
    if (MEM32(HDR3_VA + 0x2C) != 0x7FFF || fci_xbgcompat_shape_conversions() != 1)
    { nfail++; printf("FAIL shape v1: d2=%04x n=%u\n", MEM32(HDR3_VA + 0x2C), fci_xbgcompat_shape_conversions()); }
    else printf("ok   shape v1: untouched\n");

    /* v1 resource at a v0 address evicts the v0 range */
    record_range(HDR2_VA, 0x100, FCI_XBG_HDR_V1);
    write_nodes(HDR2_VA, 3, 0x7FFF);
    ntotal++;
    shape_load(HDR2_VA);
    if (MEM32(HDR2_VA + 0x2C) != 0x7FFF || fci_xbgcompat_shape_conversions() != 1)
    { nfail++; printf("FAIL shape evict: d2=%04x n=%u\n", MEM32(HDR2_VA + 0x2C), fci_xbgcompat_shape_conversions()); }
    else printf("ok   shape evict: v1 at v0 address → not patched\n");

    /* out-of-range stream: untouched, logged once */
    #define ORPHAN_VA 0x00060000u
    write_nodes(ORPHAN_VA, 1, 0x7FFF);
    ntotal++;
    shape_load(ORPHAN_VA);
    if (MEM32(ORPHAN_VA + 0x2C) != 0x7FFF || fci_xbgcompat_shape_conversions() != 1)
    { nfail++; printf("FAIL shape orphan: d2=%04x n=%u\n", MEM32(ORPHAN_VA + 0x2C), fci_xbgcompat_shape_conversions()); }
    else printf("ok   shape orphan: out-of-range untouched\n");
    shape_load(ORPHAN_VA); /* second: no additional log line */

    /* --- table overflow: fill past 64, newest v0 still converts, oldest is gone --- */

    #define OV_BASE 0x00020000u
    #define OV_STRIDE 0x1000u
    /* Fill all 64 slots with v1 ranges. HDR_VA (0x00020000) is slot 0; the loader prehook
     * tests above already put a range there, so start from slot 1. */
    for (uint32_t i = 1; i < 64; i++)
        record_range(OV_BASE + i * OV_STRIDE, 0x800, FCI_XBG_HDR_V1);
    /* Slot 0 was re-recorded as v1 by the "prehook v1" test above. All 64 slots are now v1. */

    /* 65th range: v0 at a fresh address. Evicts slot 0 (the oldest). */
    #define OV_NEW (OV_BASE + 64 * OV_STRIDE)
    record_range(OV_NEW, 0x800, FCI_XBG_HDR_V0);
    write_nodes(OV_NEW, 1, 0x7FFF);

    ntotal++;
    shape_load(OV_NEW);
    if (MEM32(OV_NEW + 0x2C) != 0x403F || fci_xbgcompat_shape_conversions() != 2)
    { nfail++; printf("FAIL overflow newest: d2=%04x n=%u\n", MEM32(OV_NEW + 0x2C), fci_xbgcompat_shape_conversions()); }
    else printf("ok   overflow newest: v0 at slot 64 still converts\n");

    /* The oldest range (OV_BASE, slot 0) was evicted: a stream there is now outside any range. */
    write_nodes(OV_BASE, 1, 0x7FFF);
    ntotal++;
    shape_load(OV_BASE);
    if (MEM32(OV_BASE + 0x2C) != 0x7FFF || fci_xbgcompat_shape_conversions() != 2)
    { nfail++; printf("FAIL overflow oldest: d2=%04x n=%u (want 7fff, 2)\n",
                      MEM32(OV_BASE + 0x2C), fci_xbgcompat_shape_conversions()); }
    else printf("ok   overflow oldest: evicted range no longer converts\n");

    /* a damaged count larger than its resource: the patch stops at the range end (OV_NEW, 0x800 bytes) */
    write_nodes(OV_NEW, 1, 0x7FFF);
    MEM32(OV_NEW + NODE_CNT_OFF) = 0x00100000u;
    MEM32(OV_NEW + 0x800) = 0x7FFF; /* node 167's d2: the first one past the range */
    ntotal++;
    shape_load(OV_NEW);
    if (MEM32(OV_NEW + 0x2C) != 0x403F || MEM32(OV_NEW + 0x800) != 0x7FFF)
    { nfail++; printf("FAIL count clamp: d2=%04x past=%04x\n", MEM32(OV_NEW + 0x2C), MEM32(OV_NEW + 0x800)); }
    else printf("ok   count clamp: writes stop at the resource end\n");

    /* --- one-shot log lines --- */
    ntotal++;
    if (!capture_ok) {
        nfail++;
        printf("FAIL log lines: no capture\n");
    } else {
        FILE *f = fopen(logpath, "r");
        int n_v0 = 0, n_shape = 0, n_orphan = 0;
        char line[256];
        if (f != NULL) {
            while (fgets(line, sizeof line, f) != NULL) {
                if (strcmp(line, "[FCI] instincts-maps: accepting Instincts model format v0\n") == 0)
                    n_v0++;
                else if (strcmp(line, "[FCI] instincts-maps: clearing v0 shape node count bits\n") == 0)
                    n_shape++;
                else if (strcmp(line, "[FCI] instincts-maps: shape stream outside any XBG resource\n") == 0)
                    n_orphan++;
            }
            fclose(f);
        }
        if (n_v0 != 1 || n_shape != 1 || n_orphan != 1)
        { nfail++; printf("FAIL log lines: v0=%d shape=%d orphan=%d (want 1,1,1)\n", n_v0, n_shape, n_orphan); }
        else printf("ok   log lines: one each\n");
    }

    printf("\n%d tests, %d failed\n", ntotal, nfail);
    return nfail ? 1 : 0;
}
