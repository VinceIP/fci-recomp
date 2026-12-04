/* Test driver for fci_ocean (src/fci_ocean.c): the self-checks (memory, validation, the
 * loop, finiteness) and a frame dump that tests/test_ocean_c.py compares against the numpy
 * reference.
 *
 *   ocean_test            the self-checks
 *   ocean_test frame <n> <patch_m> <wind_ms> <wind_dir> <amp> <small_m> <chop> <period_s>
 *                         <seed> <t>
 *                         prints "frame <n> <t>" then n*n lines of
 *                         "dhdx dhdy h J" (x fastest)
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fci_ocean.h"

static int s_failed;
static int s_n;

static void check(const char *name, int ok, const char *detail)
{
    s_n++;
    if (!ok) {
        printf("FAIL %s: %s\n", name, detail);
        s_failed++;
    } else {
        printf("ok   %s\n", name);
    }
}

static void run_checks(void)
{
    static unsigned char buf[80 * 64 * 64];
    static float out[4 * 64 * 64];
    static float out2[4 * 64 * 64];
    fci_ocean o;
    fci_ocean_params p;
    char detail[128];

    p.n = 64;
    p.patch_m = 64.0f;
    p.wind_ms = 8.0f;
    p.wind_dir = 0.5f;
    p.amp = 1.0f;
    p.small_m = 0.05f;
    p.chop = 1.0f;
    p.period_s = 10.0f;
    p.seed = 0xDEADBEEF1234ULL;

    check("mem-exact", fci_ocean_init(&o, &p, buf, fci_ocean_mem(64)) == FCI_OCEAN_OK, "init");
    {
        fci_ocean o2;
        check("mem-small", fci_ocean_init(&o2, &p, buf, fci_ocean_mem(64) - 1) == FCI_OCEAN_BAD_MEM,
              "short buffer accepted");
        fci_ocean_params q = p;
        q.n = 12;
        fci_ocean o3;
        check("bad-n", fci_ocean_init(&o3, &q, buf, fci_ocean_mem(64)) == FCI_OCEAN_BAD_N, "n=12 accepted");
        q = p;
        q.period_s = 0.0f;
        fci_ocean o4;
        check("bad-param", fci_ocean_init(&o4, &q, buf, fci_ocean_mem(64)) == FCI_OCEAN_BAD_PARAM,
              "period_s=0 accepted");
    }

    fci_ocean_frame(&o, 2.5f, out);
    int finite = 1, nonzero = 0;
    for (int i = 0; i < 64 * 64; i++) {
        for (int c = 0; c < 4; c++) {
            if (!isfinite(out[4 * i + c]))
                finite = 0;
        }
        if (fabsf(out[4 * i + 2]) > 1e-3f)
            nonzero = 1;
    }
    check("finite", finite, "non-finite value in the frame");
    check("nonzero", nonzero, "the height channel is all zero");

    /* the loop: frame(t) == frame(t + period_s) */
    fci_ocean_frame(&o, 0.37f, out);
    fci_ocean_frame(&o, 0.37f + p.period_s, out2);
    double maxd = 0.0, maxv = 1e-30;
    for (int i = 0; i < 64 * 64 * 4; i++) {
        double d = fabs((double)out[i] - (double)out2[i]);
        if (d > maxd)
            maxd = d;
        if (fabs((double)out[i]) > maxv)
            maxv = fabs((double)out[i]);
    }
    snprintf(detail, sizeof detail, "rel diff %g", maxd / maxv);
    check("loop", maxd / maxv < 1e-5, detail);

    printf("%d checks, %d failed\n", s_n, s_failed);
}

int main(int argc, char **argv)
{
    if (argc == 12 && strcmp(argv[1], "frame") == 0) {
        int n = atoi(argv[2]);
        fci_ocean_params p;
        p.n = n;
        p.patch_m = (float)atof(argv[3]);
        p.wind_ms = (float)atof(argv[4]);
        p.wind_dir = (float)atof(argv[5]);
        p.amp = (float)atof(argv[6]);
        p.small_m = (float)atof(argv[7]);
        p.chop = (float)atof(argv[8]);
        p.period_s = (float)atof(argv[9]);
        p.seed = strtoull(argv[10], 0, 10);
        float t = (float)atof(argv[11]);
        size_t mem = fci_ocean_mem(n);
        unsigned char *buf = malloc(mem);
        float *out = malloc(4 * (size_t)n * n * sizeof(float));
        fci_ocean o;
        if (!buf || !out || fci_ocean_init(&o, &p, buf, mem) != FCI_OCEAN_OK) {
            fprintf(stderr, "frame: init failed\n");
            return 1;
        }
        fci_ocean_frame(&o, t, out);
        printf("frame %d %.9g\n", n, (double)t);
        for (int i = 0; i < n * n; i++)
            printf("%.9g %.9g %.9g %.9g\n", (double)out[4 * i + 0], (double)out[4 * i + 1],
                   (double)out[4 * i + 2], (double)out[4 * i + 3]);
        free(buf);
        free(out);
        return 0;
    }
    run_checks();
    return s_failed ? 1 : 0;
}
